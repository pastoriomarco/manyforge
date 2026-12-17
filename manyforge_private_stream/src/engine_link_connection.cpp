// A receiver's end of one engine link; see engine_link_connection.hpp.

#include "manyforge_private_stream/engine_link_connection.hpp"

#include "manyforge_private_stream/packet_framing.hpp"
#include "manyforge_private_stream/private_stream_server.hpp"

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace manyforge::engine_link {

SelectionStorage::SelectionStorage(const std::size_t routes, const std::size_t mask_bytes)
    : answers_(routes), masks_(routes * mask_bytes), writer_mask_(mask_bytes) {
  free_.reserve(routes);
  for (auto index = routes; index != 0U; --index) free_.push_back(index - 1U);
}

/// A frame's payload reference. Access to the run's free indices and masks
/// is under the existing link lock. The storage owner is the frame, never
/// the answer in that storage, including when a closed link drops its queue.
struct SelectionSlot {
  std::shared_ptr<SelectionStorage> storage;
  std::size_t index;

  static bool Available(const SelectionAnswer &answer) {
    return !answer.storage->free_.empty() && answer.groups.size() <= answer.storage->writer_mask_.size();
  }

  explicit SelectionSlot(const SelectionAnswer &answer)
      : storage(answer.storage), index(storage->free_.back()) {
    storage->free_.pop_back();
    auto &saved = storage->answers_[index];
    saved = answer;
    saved.storage.reset();
    auto mask = std::span(storage->masks_).subspan(index * storage->writer_mask_.size(), answer.groups.size());
    std::copy(answer.groups.begin(), answer.groups.end(), mask.begin());
    saved.groups = mask;
  }

  SelectionAnswer Take() {
    auto answer = std::move(storage->answers_[index]);
    auto mask = std::span(storage->writer_mask_).first(answer.groups.size());
    std::copy(answer.groups.begin(), answer.groups.end(), mask.begin());
    answer.groups = mask;
    storage->free_.push_back(index);
    answer.storage = std::move(storage);
    return answer;
  }
};

namespace {

using private_stream::Fd;
using private_stream::FramingClock;
using private_stream::MessageSent;
using private_stream::PacketRead;

void Signal(const int wake) noexcept {
  const std::uint64_t one = 1U;
  // Fails only when the counter is already non-zero: woken either way.
  [[maybe_unused]] const auto written = ::write(wake, &one, sizeof(one));
}

[[nodiscard]] Fd NewEventFd() {
  Fd wake(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
  if (wake.get() < 0)
    throw std::runtime_error(std::string("eventfd failed: ") +
                             std::strerror(errno));
  return wake;
}

/// The whole messages one serving step reads at most (a Serve call never
/// waits; the rest is read at the next poll).
constexpr std::size_t kMessagesPerServe = 64U;

/// An "ordered" subject's decisive states since its last delivery (OD-470
/// (bp), 145 A): first-seen entries in order, each (member, element, value)
/// once, with an open-addressing index for the check. Both are reserved when
/// the subject is declared (its generated capacity), so recording never
/// allocates; an entry beyond the capacity is a defect of the declaration.
struct Edges {
  std::vector<FactEdgeEntry> entries;
  /// Positions + 1 of `entries` (0 = free), a power of two at least twice
  /// the capacity.
  std::vector<std::uint32_t> index;
  std::uint32_t capacity{0U};
  /// The facts published since the last delivery (the next entry's `row`).
  std::uint32_t rows{0U};
  /// A fact of another scope than the delivery's first was published: its
  /// first scope entry is kept, later scope entries are not (§8b, F18).
  bool scope_changed{false};

  [[nodiscard]] static std::size_t Hash(const FactEdgeEntry &entry) noexcept {
    return (std::size_t{entry.member} * 0x9E37'79B1U) ^ (std::size_t{entry.element} * 0x85EB'CA77U) ^
           (std::size_t{entry.value} * 0xC2B2'AE3DU);
  }

  /// The declared form, exactly (configuration time: a subject's
  /// declaration). `declared` 0 = not "ordered": the writer then fills no
  /// edges. The storage keeps its largest size (it grows here only, never on
  /// a send). What is recorded is kept: a pending subject is redeclared only
  /// to grow; a smaller form comes only with a reused index, which the
  /// producer takes only once its slot was delivered (empty).
  void Declare(const std::uint32_t declared) {
    capacity = declared;
    entries.reserve(capacity);
    std::size_t size = 2U;
    while (size < 2U * std::size_t{capacity}) size *= 2U;
    index.assign(size, 0U);
    for (std::size_t i = 0; i < entries.size(); ++i) Place(entries[i], static_cast<std::uint32_t>(i));
  }

  void Place(const FactEdgeEntry &entry, const std::uint32_t position) noexcept {
    const std::size_t mask = index.size() - 1U;
    for (std::size_t at = Hash(entry) & mask;; at = (at + 1U) & mask) {
      if (index[at] == 0U) {
        index[at] = position + 1U;
        return;
      }
    }
  }

  /// Records `entry` unless its (member, element, value) is already
  /// recorded. False: no room left (the declared capacity was too small).
  [[nodiscard]] bool Record(const FactEdgeEntry &entry) noexcept {
    if (capacity == 0U) return false;  // not declared as an "ordered" subject
    const std::size_t mask = index.size() - 1U;
    for (std::size_t at = Hash(entry) & mask;; at = (at + 1U) & mask) {
      const std::uint32_t held = index[at];
      if (held == 0U) break;
      const auto &other = entries[held - 1U];
      if (other.member == entry.member && other.element == entry.element && other.value == entry.value)
        return true;
    }
    if (entries.size() == capacity) return false;
    entries.push_back(entry);
    Place(entry, static_cast<std::uint32_t>(entries.size() - 1U));
    return true;
  }

  /// After a delivery: empty again (memory writes only).
  void Clear() noexcept {
    entries.clear();
    std::fill(index.begin(), index.end(), 0U);
    rows = 0U;
    scope_changed = false;
  }
};

/// A slot of the connection's one queue (OD-470 (bo), (bp)): an answer
/// frame (`accepted`, `result`, a queued or pending fact), or a declared
/// subject's latest fact with, for an "ordered" fact, its edges since its last
/// delivery. Slots are linked in send order; their storage is fixed at
/// configuration and never grows on a send.
struct Slot {
  std::variant<std::string, SelectionSlot> payload;
  std::string &Bytes() { return std::get<std::string>(payload); }
  std::uint32_t prev{0U};
  std::uint32_t next{0U};
  bool linked{false};
  /// Frame slots only: slots removed (RemoveFrameSlots) while this was the
  /// last frame queued; they leave `frame_limit` when it is taken.
  std::size_t retire{0U};
  /// Subject slots of an "ordered" fact only (capacity 0 otherwise).
  Edges edges;
};

/// A slot reference: frame slot `i` is `i`, subject slot `j` is
/// `kSubjectRef | j`; kNoSlot ends the list.
constexpr std::uint32_t kSubjectRef = 0x8000'0000U;
constexpr std::uint32_t kNoSlot = 0xFFFF'FFFFU;

/// What the writer takes from the head of the queue, outside the lock.
struct Taken {
  std::string bytes;
  SelectionAnswer selection;
  /// An "ordered" fact whose edges could not be written: a defect.
  bool edges_failed{false};
};

/// The connection and the outgoing side of one link. `mutex` is the link's
/// one leaf lock: it guards the slots, the order list, `open`, `ending`,
/// `hello` and `last`, only for memory work.
struct LinkCore {
  explicit LinkCore(const std::size_t maximum) : stop(NewEventFd()), maximum_bytes(maximum) {}

  [[nodiscard]] int fd() const noexcept {
    return connection != nullptr ? connection->get() : -1;
  }

  [[nodiscard]] Slot &At(const std::uint32_t ref) {
    return (ref & kSubjectRef) != 0U ? subjects[ref & ~kSubjectRef] : frames[ref];
  }

  /// Links `ref` at the tail (lock held).
  void LinkLocked(const std::uint32_t ref) {
    Slot &slot = At(ref);
    slot.linked = true;
    slot.prev = tail;
    slot.next = kNoSlot;
    if (tail == kNoSlot)
      head = ref;
    else
      At(tail).next = ref;
    tail = ref;
  }

  /// Unlinks `ref` (lock held).
  void UnlinkLocked(const std::uint32_t ref) {
    Slot &slot = At(ref);
    if (slot.prev == kNoSlot)
      head = slot.next;
    else
      At(slot.prev).next = slot.next;
    if (slot.next == kNoSlot)
      tail = slot.prev;
    else
      At(slot.next).prev = slot.prev;
    slot.linked = false;
  }

  /// Configuration time (the hello, a run's open, the declared subjects):
  /// the slots' storage grows here only, never on a send (lock held).
  void AddFrameSlotsLocked(const std::size_t count) {
    frame_limit += count;
    if (frames.size() >= frame_limit) return;
    const auto first = static_cast<std::uint32_t>(frames.size());
    frames.resize(frame_limit);
    free_frames.reserve(frame_limit);
    for (auto index = static_cast<std::uint32_t>(frame_limit); index-- > first;)
      free_frames.push_back(index);
  }

  /// Ends the link (lock held): nothing more is queued; the writer sends
  /// `final_frame` if any and shuts the connection down. What is still
  /// queued is not sent (its storage stays with the slots).
  void EndLocked(std::optional<std::string> final_frame) {
    open = false;
    ending = true;
    if (final_frame.has_value())
      last = std::move(final_frame);
    head = tail = kNoSlot;
  }

  /// Set before the writer starts; closed after it ended.
  std::unique_ptr<Fd> connection;
  /// Ends every wait of the link's threads once written; never drained.
  Fd stop;
  std::size_t maximum_bytes;
  std::mutex mutex;
  std::condition_variable_any ready;
  /// Frame slots: the engine's outstanding routes x 2 (accepted + result),
  /// added at the hello (owner routes) and at each run's open; the storage
  /// keeps its largest size, `frame_limit` is what is admitted now.
  std::vector<Slot> frames;
  std::vector<std::uint32_t> free_frames;
  std::size_t frame_limit{0U};
  std::size_t frames_in_use{0U};
  /// The frame slot queued last (frames leave in their queue order).
  std::uint32_t last_frame{kNoSlot};
  /// One slot per declared subject (index chosen by the producer).
  std::vector<Slot> subjects;
  std::uint32_t head{kNoSlot};
  std::uint32_t tail{kNoSlot};
  std::optional<std::string> hello;
  bool open{false};
  bool ending{false};
  std::optional<std::string> last;
};


/// The error frame of a defect found here (a few hundred bytes: always
/// within the bound).
[[nodiscard]] std::string DefectFrame(const ReceiverProfile &profile, const std::string_view code,
                                      const std::optional<link::ErrorReason> reason) {
  // The code's arm without members; the reason names the defect.
  return EncodeErrorFrame(profile.link, CodeError(code, reason, profile.producer)).value_or(std::string());
}

/// The writer of one link: takes the head of the one queue (an "ordered"
/// subject's fact gets its edges), sends it, and waits only for work or
/// socket room. One slot at a time, so a subject that changes again before
/// its turn is updated in its slot, not queued twice.
void RunWriter(LinkCore &core, const ReceiverProfile &profile,
               const std::stop_token stop) noexcept {
  const auto send = [&](const std::string_view bytes) {
    return private_stream::SendMessage(core.fd(), core.stop.get(), bytes,
                                       core.maximum_bytes, std::nullopt);
  };
  const auto end_here = [&](const std::string_view code, const std::optional<link::ErrorReason> reason) {
    const std::string last = DefectFrame(profile, code, reason);
    {
      const std::lock_guard lock(core.mutex);
      core.EndLocked(std::nullopt);
    }
    if (send(last) != MessageSent::kStopped)
      static_cast<void>(::shutdown(core.fd(), SHUT_RDWR));
  };
  try {
    for (;;) {
      Taken item;
      std::optional<std::string> last;
      bool ending = false;
      {
        std::unique_lock lock(core.mutex);
        core.ready.wait(lock, stop, [&] {
          return core.hello.has_value() || core.head != kNoSlot || core.ending;
        });
        if (stop.stop_requested())
          return;
        if (core.hello.has_value()) {
          item.bytes = std::move(*core.hello);
          core.hello.reset();
        } else if (core.head != kNoSlot) {
          const std::uint32_t ref = core.head;
          core.UnlinkLocked(ref);
          Slot &slot = core.At(ref);
          if (auto *selection = std::get_if<SelectionSlot>(&slot.payload)) {
            item.selection = selection->Take();
          } else {
            item.bytes.swap(slot.Bytes());
          }
          if ((ref & kSubjectRef) != 0U) {
            // An "ordered" fact: its edges since the last delivery go into
            // the frame's placeholders (memory writes only), then the slot
            // starts empty for the next delivery.
            if (slot.edges.capacity != 0U) {
              item.edges_failed = !SetFactEdges(profile.link, item.bytes, slot.edges.entries);
              slot.edges.Clear();
            }
          } else {
            core.free_frames.push_back(ref);
            --core.frames_in_use;
            core.frame_limit -= std::min(core.frame_limit, std::exchange(slot.retire, 0U));
          }
        } else {
          ending = true;
          last = std::move(core.last);
          core.last.reset();
        }
      }
      if (ending) {
        if (last.has_value() && send(*last) == MessageSent::kStopped)
          return;
        static_cast<void>(::shutdown(core.fd(), SHUT_RDWR));
        return;
      }
      // An "ordered" fact its producer did not encode for its edges is a
      // defect of this side's own frame: its error frame ends the link.
      if (item.edges_failed) {
        end_here(profile.own_frame_invalid_code, link::ErrorReason::fact_not_encoded_for_edges);
        return;
      }
      const auto sent = item.selection.encode ? send(item.selection.encode(item.selection)) : send(item.bytes);
      if (sent == MessageSent::kStopped)
        return;
      if (sent != MessageSent::kSent) {
        // On a Unix socket a send fails only when the peer is gone; the
        // serving thread sees the end at once.
        static_cast<void>(::shutdown(core.fd(), SHUT_RDWR));
        return;
      }
    }
  } catch (...) {
    // Composing a frame fails only on memory: the link ends.
    static_cast<void>(::shutdown(core.fd(), SHUT_RDWR));
  }
}

/// Whether a verified message of `which` is a request.
[[nodiscard]] bool IsRequest(const Link which, const std::string_view verified) noexcept {
  switch (which) {
    case Link::kL1:
      return L1RequestOf(verified) != nullptr;
    case Link::kL2:
      return L2RequestOf(verified) != nullptr;
    case Link::kL3:
      break;
  }
  return L3RequestOf(verified) != nullptr;
}

}  // namespace

std::string_view CloseCauseName(const CloseCause cause) noexcept {
  switch (cause) {
    case CloseCause::kPeerClosed:
      return "closed_by_peer";
    case CloseCause::kPeerError:
      return "peer_error";
    case CloseCause::kViolation:
      return "protocol_violation";
    case CloseCause::kReceiveFailed:
      return "receive_failed";
    case CloseCause::kClosedHere:
      return "closed_here";
    case CloseCause::kPeerStoppedReading:
      return "peer_stopped_reading";
  }
  return "closed_by_peer";
}

link::ErrorReason CloseCauseReason(const CloseCause cause) noexcept {
  switch (cause) {
    case CloseCause::kPeerClosed:
      return link::ErrorReason::closed_by_peer;
    case CloseCause::kPeerError:
      return link::ErrorReason::peer_error;
    case CloseCause::kViolation:
      return link::ErrorReason::protocol_violation;
    case CloseCause::kReceiveFailed:
      return link::ErrorReason::receive_failed;
    case CloseCause::kClosedHere:
      return link::ErrorReason::closed_here;
    case CloseCause::kPeerStoppedReading:
      return link::ErrorReason::peer_stopped_reading;
  }
  return link::ErrorReason::closed_by_peer;
}

// ---------------------------------------------------------------------------
// EngineLinkReceiver
// ---------------------------------------------------------------------------

struct EngineLinkReceiver::State {
  explicit State(const ReceiverProfile selected)
      : core(selected.maximum_frame_bytes), profile(selected) {}

  /// Queues one answer frame in a free frame slot. No free slot: the engine
  /// has more answers pending than its routes allow, i.e. it stopped
  /// reading: a link fault, the link ends (OD-470 (bo)) after its typed error
  /// frame, which the writer sends (C21, OD-492 S4-B3; never sent here).
  bool PushFrame(std::string frame, const SelectionAnswer *selection = nullptr) {
    bool queued = false;
    {
      const std::lock_guard lock(core.mutex);
      if (!core.open)
        return false;
      if (core.frames_in_use >= core.frame_limit || core.free_frames.empty() ||
          (selection != nullptr && !SelectionSlot::Available(*selection))) {
        core.EndLocked(DefectFrame(profile, profile.frame_invalid_code, link::ErrorReason::answers_over_routes));
      } else {
        queued = true;
        const std::uint32_t ref = core.free_frames.back();
        core.free_frames.pop_back();
        ++core.frames_in_use;
        auto &payload = core.frames[ref].payload;
        if (selection != nullptr)
          payload.emplace<SelectionSlot>(*selection);
        else
          payload.emplace<std::string>(std::move(frame));
        core.LinkLocked(ref);
        core.last_frame = ref;
      }
    }
    core.ready.notify_one();
    return queued;
  }

  /// A declared subject's latest fact (OD-470 (bp), 145 A): its slot keeps
  /// the latest frame and moves to the tail (the fact never goes ahead of a
  /// frame handed over before the change it shows). An "ordered" fact also
  /// records its deciding members as entries of this row: first-seen, each
  /// (member, element, value) once; a scope member's element is the scope
  /// ordinal: 0 for the scope of the delivery's first fact; a fact of another
  /// scope records its first scope entry with ordinal 1, and later facts of
  /// the delivery record no scope entry (every wait has decided by then,
  /// §8b F18). A subject outside the declared slots, or an entry beyond the
  /// declared capacity, is a defect of the producer: the link ends after its
  /// typed error frame, which the writer sends (C21, OD-492 S4-B3).
  bool PushSubject(const std::uint32_t subject, std::string frame, const FactView fact, const bool ordered) {
    std::string replaced;  // destroyed after the lock
    bool queued = false;
    {
      const std::lock_guard lock(core.mutex);
      if (!core.open)
        return false;
      std::optional<link::ErrorReason> defect;
      if (subject >= core.subjects.size()) defect = link::ErrorReason::fact_undeclared_subject;
      if (!defect) {
        const std::uint32_t ref = kSubjectRef | subject;
        Slot &slot = core.subjects[subject];
        if (ordered && !RecordEdges(slot, fact)) defect = link::ErrorReason::ordered_fact_over_capacity;
        if (!defect) {
          if (slot.linked) core.UnlinkLocked(ref);
          replaced.swap(slot.Bytes());
          slot.Bytes() = std::move(frame);
          core.LinkLocked(ref);
          queued = true;
        }
      }
      if (defect) core.EndLocked(DefectFrame(profile, profile.own_frame_invalid_code, defect));
    }
    core.ready.notify_one();
    return queued;
  }

  /// The entries of one published "ordered" fact (lock held; memory only).
  /// `slot.Bytes()` is still the previous fact of this delivery, if any.
  [[nodiscard]] bool RecordEdges(Slot &slot, const FactView fact) noexcept {
    Edges &edges = slot.edges;
    std::uint32_t scope = 0U;
    bool scope_entries = true;
    bool first_scope_entry_only = false;
    if (edges.rows != 0U) {
      if (edges.scope_changed) {
        scope_entries = false;
      } else if (!FactScopeSame(profile.link, FactOf(profile.link, slot.Bytes()), fact)) {
        edges.scope_changed = true;
        scope = 1U;
        first_scope_entry_only = true;
      }
    }
    bool recorded = true;
    bool scope_entry_taken = false;
    ForEachFactEdge(profile.link, fact,
                    [&](const std::uint8_t member, std::uint32_t element, const std::uint32_t value) {
                      if (element == link::catalog::kFactScopeElement) {
                        if (!scope_entries || (first_scope_entry_only && scope_entry_taken)) return;
                        element = scope;
                        scope_entry_taken = true;
                      }
                      recorded = recorded && edges.Record(FactEdgeEntry{edges.rows, member, element, value});
                    });
    ++edges.rows;
    return recorded;
  }

  LinkCore core;
  ReceiverProfile profile;
};

/// The serving thread's own state.
struct EngineLinkReceiver::Serving {
  enum class Phase {
    kListening,  ///< no connection
    kHello,      ///< a connection whose hello has not arrived
    kHeld,       ///< the link
    kEnded,      ///< the link closed; every later connection is closed
  };

  Phase phase{Phase::kListening};
  std::optional<Fd> pending;
  std::string partial;
  bool over{false};
  std::string application_start_id;
  RequestHandler handler;
  HeldHandler held;
  std::jthread writer;
};

EngineLinkReceiver::EngineLinkReceiver(const ReceiverProfile profile,
                                       std::string application_start_id,
                                       RequestHandler handler, HeldHandler held)
    : state_(std::make_shared<State>(profile)),
      serving_(std::make_unique<Serving>()) {
  serving_->application_start_id = std::move(application_start_id);
  serving_->handler = std::move(handler);
  serving_->held = std::move(held);
  // The one read buffer of the link, at its engine-frame bound, reserved at
  // construction: reading a message never grows it.
  serving_->partial.reserve(profile.maximum_engine_frame_bytes);
}

EngineLinkReceiver::~EngineLinkReceiver() {
  Signal(state_->core.stop.get());
  serving_->writer.request_stop();
  if (serving_->writer.joinable())
    serving_->writer.join();
}

int EngineLinkReceiver::connection() const noexcept {
  switch (serving_->phase) {
    case Serving::Phase::kHello:
      return serving_->pending->get();
    case Serving::Phase::kHeld:
      return state_->core.fd();
    case Serving::Phase::kListening:
    case Serving::Phase::kEnded:
      break;
  }
  return -1;
}

void EngineLinkReceiver::Serve(const int listening, const short listening_revents,
                               const short connection_revents) {
  auto &serving = *serving_;
  auto &profile = state_->profile;
  // Ends the held link; `final_frame` is the error frame of a defect found
  // here. The receiver does nothing more (OD-122, OD-116).
  const auto end = [&](std::optional<std::string> final_frame) {
    {
      const std::lock_guard lock(state_->core.mutex);
      state_->core.EndLocked(std::move(final_frame));
    }
    state_->core.ready.notify_all();
    serving.phase = Serving::Phase::kEnded;
  };
  const auto fail = [&](const std::string_view code, const std::optional<link::ErrorReason> reason) {
    end(DefectFrame(profile, code, reason));
  };
  // A connection whose hello fails gets its error frame if the socket has
  // room now, and is closed; the receiver goes on listening.
  const auto refuse = [&](const std::string_view code, const std::optional<link::ErrorReason> reason) {
    static_cast<void>(private_stream::SendMessage(
        serving.pending->get(), -1, DefectFrame(profile, code, reason),
        profile.maximum_frame_bytes, FramingClock::now()));
    serving.pending.reset();
    serving.phase = Serving::Phase::kListening;
  };
  // One whole message of the connection; false once it ended.
  const auto handle = [&](std::string message, const bool over) {
    if (serving.phase == Serving::Phase::kHello) {
      if (over || !Verify(profile.link, message)) {
        // An oversized frame: its code says it all.
        refuse(over ? profile.frame_oversized_code : profile.frame_invalid_code,
               over ? std::nullopt : std::optional(link::ErrorReason::frame_not_verified));
        return false;
      }
      const auto *hello = HelloOf(profile.link, message);
      const auto check =
          hello == nullptr ? HelloCheck::kWrongRole
                           : CheckHello(profile.link, *hello, Role::program_runner,
                                        serving.application_start_id);
      if (check == HelloCheck::kSchemaVersionMismatch) {
        refuse(kSchemaVersionMismatchCode, std::nullopt);
        return false;
      }
      if (check == HelloCheck::kOtherApplicationStart) {
        refuse(kStaleApplicationStartCode, std::nullopt);
        return false;
      }
      if (check != HelloCheck::kAccepted) {
        refuse(profile.frame_invalid_code, link::ErrorReason::hello_invalid);
        return false;
      }
      // A receiver's hello carries no owner routes (common.fbs Hello).
      auto hello_bytes = EncodeHello(profile.link, profile.role, serving.application_start_id, 0U);
      // The engine's owner routes (its requests outside a run's routes):
      // each takes at most an `accepted` and a `result` (OD-470 (bo)). A
      // run's routes are added at its open (AddFrameSlots).
      const std::size_t owner_frames = std::size_t{hello->owner_routes()} * 2U;
      {
        const std::lock_guard lock(state_->core.mutex);
        state_->core.connection = std::make_unique<Fd>(std::move(*serving.pending));
        state_->core.AddFrameSlotsLocked(owner_frames);
        state_->core.hello = std::move(hello_bytes);
        state_->core.open = true;
      }
      serving.pending.reset();
      serving.phase = Serving::Phase::kHeld;
      serving.writer = std::jthread([state = state_](const std::stop_token stop) {
        RunWriter(state->core, state->profile, stop);
      });
      if (serving.held) serving.held();
      return true;
    }
    if (over) {
      fail(profile.frame_oversized_code, std::nullopt);
      return false;
    }
    if (!Verify(profile.link, message)) {
      fail(profile.frame_invalid_code, link::ErrorReason::frame_not_verified);
      return false;
    }
    if (ErrorOf(profile.link, message) != nullptr) {
      end(std::nullopt);
      return false;
    }
    // OD-470 (bo): the routes a run can hold outstanding on this link, sent
    // by the engine (the one owner of its route table) at the run's open and
    // close: frame slots for its `accepted` and `result` frames.
    if (const auto *notice = RunCapacityOf(profile.link, message)) {
      if (notice->closed())
        RemoveFrameSlots(std::size_t{notice->routes()} * 2U);
      else
        AddFrameSlots(std::size_t{notice->routes()} * 2U);
      return true;
    }
    if (!IsRequest(profile.link, message)) {
      fail(profile.frame_invalid_code, HelloOf(profile.link, message) != nullptr ? link::ErrorReason::second_hello
                                                                                 : link::ErrorReason::frame_never_sent);
      return false;
    }
    serving.handler(ReceivedRequest(profile.link, std::move(message)));
    return true;
  };

  if (connection_revents != 0 && connection() >= 0) {
    // Bounded per step: at most kMessagesPerServe whole messages; what is
    // left keeps the connection readable for the next poll.
    for (std::size_t messages = 0U; messages < kMessagesPerServe;) {
      const auto read = private_stream::ReadPacket(
          connection(), -1, serving.partial, profile.maximum_engine_frame_bytes,
          serving.over, FramingClock::now());
      if (read == PacketRead::kMore)
        continue;
      if (read == PacketRead::kTimedOut)
        break;
      if (read == PacketRead::kLast) {
        // The request's own bytes (it outlives the read: an element's line,
        // the pool, the Manager's scene hand-off): one allocation of the
        // message's exact size. The read buffer keeps its capacity.
        std::string message(serving.partial);
        serving.partial.clear();
        const bool over = std::exchange(serving.over, false);
        ++messages;
        if (handle(std::move(message), over))
          continue;
        break;
      }
      // The engine closed (or the read failed).
      serving.partial.clear();
      serving.over = false;
      if (serving.phase == Serving::Phase::kHello) {
        serving.pending.reset();
        serving.phase = Serving::Phase::kListening;
      } else {
        end(std::nullopt);
      }
      break;
    }
  }
  if ((listening_revents & POLLIN) == 0)
    return;
  for (;;) {
    Fd client(::accept4(listening, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
    if (client.get() < 0) {
      if (errno == EINTR || errno == ECONNABORTED)
        continue;
      return;  // EAGAIN: none left (or a transient accept failure).
    }
    // One connection at a time, one link per lifetime: any other closes.
    if (serving.phase != Serving::Phase::kListening ||
        !private_stream::PeerIsSameUser(client.get()))
      continue;
    serving.pending.emplace(std::move(client));
    serving.phase = Serving::Phase::kHello;
  }
}

void EngineLinkReceiver::Run(const int listening, const std::stop_token stop) {
  const Fd wake = NewEventFd();
  const std::stop_callback wake_on_stop(stop, [&wake] { Signal(wake.get()); });
  while (!stop.stop_requested()) {
    pollfd ready[3]{{listening, POLLIN, 0},
                    {wake.get(), POLLIN, 0},
                    {connection(), POLLIN, 0}};
    const int count = ::poll(ready, 3, -1);
    if (count < 0 && errno == EINTR)
      continue;
    if (count < 0 || (ready[1].revents & POLLIN) != 0 ||
        (ready[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
      return;
    Serve(listening, ready[0].revents, ready[2].revents);
  }
}

bool EngineLinkReceiver::Send(std::string frame) {
  return state_->PushFrame(std::move(frame));
}

bool EngineLinkReceiver::SendSelection(const SelectionAnswer &answer) {
  return state_->PushFrame({}, &answer);
}

bool EngineLinkReceiver::Publish(const std::uint32_t subject, std::string fact_frame) {
  const Link which = state_->profile.link;
  // Read before the lock: the producer's own bytes.
  const FactView fact = FactOf(which, fact_frame);
  switch (FactFormOf(which, fact)) {
    case link::catalog::FactForm::kQueued:
    case link::catalog::FactForm::kPending:
      // Each change is its own frame (a frame slot, counted by its producer).
      return state_->PushFrame(std::move(fact_frame));
    case link::catalog::FactForm::kOrdered:
      return state_->PushSubject(subject, std::move(fact_frame), fact, true);
    case link::catalog::FactForm::kLatest:
      break;
  }
  return state_->PushSubject(subject, std::move(fact_frame), fact, false);
}

void EngineLinkReceiver::AddFrameSlots(const std::size_t frames) {
  const std::lock_guard lock(state_->core.mutex);
  state_->core.AddFrameSlotsLocked(frames);
}

void EngineLinkReceiver::RemoveFrameSlots(const std::size_t frames) {
  const std::lock_guard lock(state_->core.mutex);
  auto &core = state_->core;
  // C3, C17: the closed scope's frames queued before this call keep their
  // slots until they are taken; then the slots leave the admitted count.
  if (core.last_frame != kNoSlot && core.frames[core.last_frame].linked)
    core.frames[core.last_frame].retire += frames;
  else
    core.frame_limit -= std::min(core.frame_limit, frames);
}

void EngineLinkReceiver::DeclareSubject(const std::uint32_t subject, const std::uint32_t edge_capacity) {
  const std::lock_guard lock(state_->core.mutex);
  auto &core = state_->core;
  if (core.subjects.size() <= subject) core.subjects.resize(std::size_t{subject} + 1U);
  core.subjects[subject].edges.Declare(edge_capacity);
}

bool EngineLinkReceiver::SubjectPending(const std::uint32_t subject) const {
  const std::lock_guard lock(state_->core.mutex);
  const auto &core = state_->core;
  return subject < core.subjects.size() && core.subjects[subject].linked;
}

bool EngineLinkReceiver::SendRefusal(const std::uint64_t request_id, const LinkErrorIn &error) {
  return state_->PushFrame(EncodeReceiverRefusal(state_->profile, request_id, error));
}

bool EngineLinkReceiver::SendRefusal(const std::uint64_t request_id, const link::LinkError &error) {
  return state_->PushFrame(EncodeReceiverRefusal(state_->profile, request_id, error));
}

}  // namespace manyforge::engine_link
