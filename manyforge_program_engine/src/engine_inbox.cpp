#include "manyforge_program_engine/engine_inbox.hpp"

#include <memory>
#include <utility>

namespace manyforge::program_engine {

EngineInbox::EngineInbox(const MonotonicClock &clock, LoopWaiter &waiter)
    : clock_(clock), waiter_(waiter) {}

void EngineInbox::PostFrame(const LinkId link,
                            engine_link::ReceiverFrame frame) {
  if (auto *accepted = std::get_if<engine_link::Accepted>(&frame)) {
    Post(LinkFrame{link, std::move(*accepted)});
  } else if (auto *result = std::get_if<engine_link::Result>(&frame)) {
    Post(LinkFrame{link, std::move(*result)});
  } else if (auto *fact = std::get_if<engine_link::Fact>(&frame)) {
    Post(LinkFrame{link, std::move(*fact)});
  }
  // A hello or an error frame is the link's own (EngineLink consumes both).
}

void EngineInbox::PostLinkClosed(const LinkId link,
                                 engine_link::LinkClosed closed) {
  Post(LinkLost{link, std::make_shared<const engine_link::LinkClosed>(
                          std::move(closed))});
}

void EngineInbox::PostCommand(Command command) { Post(std::move(command)); }

void EngineInbox::PostOperatorCommand(OperatorCommand command) { Post(std::move(command)); }

void EngineInbox::Post(std::variant<LinkFrame, LinkLost, Command, OperatorCommand> item) {
  InboxItem posted{clock_.Now(), std::move(item)};
  bool was_empty = false;
  {
    const std::lock_guard lock(mutex_);
    was_empty = items_.empty();
    items_.push_back(std::move(posted));
  }
  // A non-empty inbox was signalled by its first item and not drained yet.
  if (was_empty)
    waiter_.Signal();
}

std::vector<InboxItem> EngineInbox::Drain() {
  std::vector<InboxItem> drained;
  {
    const std::lock_guard lock(mutex_);
    drained.swap(items_);
  }
  return drained;
}

}  // namespace manyforge::program_engine
