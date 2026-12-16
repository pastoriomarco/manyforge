#include "manyforge_headless/model_receiver_link.hpp"

#include "manyforge_headless/gateway_core.hpp"

#include <fcntl.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <utility>

#include <manyforge_core/types/typed_error.hpp>

namespace manyforge::headless {
namespace {

namespace el = engine_link;
constexpr std::string_view kSocketUnavailable = "model_receiver_socket_unavailable";
constexpr std::string_view kProducer = "model_receiver";

[[nodiscard]] gateway::GatewayError Failure(const link::ErrorReason reason) {
  auto error = core::MakeError(kSocketUnavailable, reason);
  error.producer = std::string(kProducer);
  return gateway::GatewayError(std::move(error));
}

[[noreturn]] void Refuse(const link::ErrorReason reason) { throw Failure(reason); }
[[noreturn]] void Fail(const link::ErrorReason reason) {
  auto error = core::MakeError(kSocketUnavailable, reason);
  error.producer = std::string(kProducer);
  core::SetExternalText(error, std::strerror(errno));
  throw gateway::GatewayError(std::move(error));
}

struct Descriptor {
  int fd{-1};
  Descriptor() = default;
  explicit Descriptor(const int value) : fd(value) {}
  Descriptor(const Descriptor &) = delete;
  Descriptor &operator=(const Descriptor &) = delete;
  ~Descriptor() {
    if (fd >= 0)
      ::close(fd);
  }
};

}  // namespace

/// The listening socket, bound through the root's directory descriptor and
/// held under the single-server lock `.model-receiver.sock.lock` (as
/// program_link.cpp's BoundSocket binds the engine's sockets); removed again
/// when it is still the one bound here.
struct ModelReceiverServer::Bound {
  explicit Bound(const std::filesystem::path &root) {
    const std::string leaf(el::kModelReceiverSocketName);
    directory.fd = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directory.fd < 0)
      Fail(link::ErrorReason::open);
    struct stat status {};
    if (::fstat(directory.fd, &status) != 0)
      Fail(link::ErrorReason::stat);
    if (!S_ISDIR(status.st_mode) || status.st_uid != ::geteuid() ||
        (status.st_mode & (S_IWGRP | S_IWOTH)) != 0)
      Refuse(link::ErrorReason::root_unsafe);
    const std::string lock_name = "." + leaf + ".lock";
    lock.fd = ::openat(directory.fd, lock_name.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW,
                       S_IRUSR | S_IWUSR);
    if (lock.fd < 0)
      Fail(link::ErrorReason::open);
    if (::flock(lock.fd, LOCK_EX | LOCK_NB) != 0) {
      if (errno == EWOULDBLOCK)
        Refuse(link::ErrorReason::server_already_running);
      Fail(link::ErrorReason::acquire);
    }
    struct stat existing {};
    if (::fstatat(directory.fd, leaf.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0) {
      // Under the lock: a socket an ended receiver of this user left.
      if (!S_ISSOCK(existing.st_mode) || existing.st_uid != ::geteuid())
        Refuse(link::ErrorReason::path_not_socket);
      if (::unlinkat(directory.fd, leaf.c_str(), 0) != 0)
        Fail(link::ErrorReason::remove);
    } else if (errno != ENOENT) {
      Fail(link::ErrorReason::stat);
    }
    const std::string path = "/proc/self/fd/" + std::to_string(directory.fd) + "/" + leaf;
    sockaddr_un address{};
    if (path.size() >= sizeof(address.sun_path))
      Refuse(link::ErrorReason::filename_invalid);
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
    listener.fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listener.fd < 0)
      Fail(link::ErrorReason::socket);
    if (::bind(listener.fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0)
      Fail(link::ErrorReason::bind);
    struct stat bound_status {};
    if (::fstatat(directory.fd, leaf.c_str(), &bound_status, AT_SYMLINK_NOFOLLOW) != 0)
      Fail(link::ErrorReason::stat);
    device = bound_status.st_dev;
    inode = bound_status.st_ino;
    bound = true;
    if (::fchmodat(directory.fd, leaf.c_str(), S_IRUSR | S_IWUSR, 0) != 0)
      Fail(link::ErrorReason::chmod);
    if (::listen(listener.fd, 8) != 0)
      Fail(link::ErrorReason::listen);
  }
  ~Bound() {
    const std::string leaf(el::kModelReceiverSocketName);
    struct stat current {};
    if (bound && ::fstatat(directory.fd, leaf.c_str(), &current, AT_SYMLINK_NOFOLLOW) == 0 &&
        current.st_dev == device && current.st_ino == inode)
      static_cast<void>(::unlinkat(directory.fd, leaf.c_str(), 0));
  }
  Bound(const Bound &) = delete;
  Bound &operator=(const Bound &) = delete;

  Descriptor directory;
  /// Declared before the listener: released after the socket is removed.
  Descriptor lock;
  Descriptor listener;
  dev_t device{};
  ino_t inode{};
  bool bound{false};
};

ModelReceiverServer::ModelReceiverServer(const std::filesystem::path &manager_run_root,
                                         std::string application_start_id)
    : bound_(std::make_unique<Bound>(manager_run_root)) {
  receiver_ = std::make_unique<el::EngineLinkReceiver>(
      el::kModelReceiverReceiver, std::move(application_start_id), [this](el::ReceivedRequest request) {
        // On the link thread: memory only. One element per request (E5):
        // every L3 row names the model element (l3.fbs), so an element that
        // also names a component or a command target is not the model
        // element alone and is refused at once.
        const link::L3Element *element = request.l3()->element();
        if (element->component_id() != nullptr || element->command_target_id() != nullptr) {
          const auto invalid =
              el::CodeError("model_receiver_request_invalid",
                            link::ErrorReason::model_element_only, kProducer);
          static_cast<void>(receiver_->SendRefusal(request.request_id(), invalid));
          return;
        }
        {
          const std::lock_guard lock(mutex_);
          if (closed_)
            return;
          queue_.push_back(std::move(request));
        }
        ready_.notify_one();
      });
  const int listening = bound_->listener.fd;
  thread_ = std::jthread([this, listening](const std::stop_token stop) {
    static_cast<void>(::pthread_setname_np(::pthread_self(), "mf_model_link"));
    receiver_->Run(listening, stop);
  });
}

ModelReceiverServer::~ModelReceiverServer() { Close(); }

std::optional<el::ReceivedRequest> ModelReceiverServer::Next(const std::chrono::milliseconds wait) {
  std::unique_lock lock(mutex_);
  ready_.wait_for(lock, wait, [this] { return closed_ || !queue_.empty(); });
  if (closed_ || queue_.empty())
    return std::nullopt;
  el::ReceivedRequest request = std::move(queue_.front());
  queue_.pop_front();
  return request;
}

bool ModelReceiverServer::SendResult(const std::uint64_t request_id, std::string frame) {
  if (frame.size() > el::kModelReceiverReceiver.maximum_frame_bytes) {
    const auto too_large =
        el::CodeError(el::kModelReceiverReceiver.frame_too_large_code,
                      link::ErrorReason::member_over_capacity,
                      el::kModelReceiverReceiver.producer);
    return receiver_->SendRefusal(request_id, too_large);
  }
  return receiver_->Send(std::move(frame));
}

void ModelReceiverServer::Close() noexcept {
  {
    const std::lock_guard lock(mutex_);
    if (closed_)
      return;
    closed_ = true;
    queue_.clear();
  }
  ready_.notify_all();
  if (thread_.joinable()) {
    thread_.request_stop();
    thread_.join();
  }
  // The link itself ends with the receiver (destructor): a Send* racing the
  // close still finds it and is dropped. The socket is removed now.
  bound_.reset();
}

}  // namespace manyforge::headless
