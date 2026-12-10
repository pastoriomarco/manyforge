#include "manyforge_program_engine/value_publication.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <charconv>
#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

constexpr std::size_t kMaximumFaultMessageBytes = 1024U;

/// bbkey_publication.py `publisher_fault_error`: the message bounded to
/// 1 KiB at a character boundary.
[[nodiscard]] TypedError FaultError(std::string message) {
  if (message.empty())
    message = std::string(codes::kProgramBbkeyPublicationFailed);
  if (message.size() > kMaximumFaultMessageBytes) {
    std::size_t cut = kMaximumFaultMessageBytes;
    while (cut > 0U && (static_cast<unsigned char>(message[cut]) & 0xC0U) == 0x80U)
      --cut;
    message.resize(cut);
  }
  return TypedError::Plain(codes::kProgramBbkeyPublicationFailed, message);
}

/// A refusal's `reason` detail (its code has no details shape of its own:
/// the fallback arm's text members, error_details.fbs).
[[nodiscard]] std::string ErrorReason(const link::LinkError &error) {
  const auto *fallback = error.details_as_fallback();
  const auto *members = fallback != nullptr ? fallback->rest_members() : nullptr;
  const auto *reason = members != nullptr ? members->LookupByKey("reason") : nullptr;
  return reason != nullptr ? reason->value()->str() : std::string();
}

}  // namespace

ValuePublisher::ValuePublisher(PublicationScope scope,
                               const std::uint64_t source_ordinal,
                               PublicationFaultSink *faults)
    : scope_(std::move(scope)), source_ordinal_(source_ordinal), faults_(faults) {}

std::optional<std::string> ValuePublisher::Rows(
    const std::vector<PublishedChange> &changes,
    std::map<std::string, PublicationRow, std::less<>> &rows) const {
  // bbkey_publication.py `_row`.
  for (const auto &change : changes) {
    PublicationRow row;
    row.name = change.key;
    if (change.value_type == "bool")
      row.value_type = link::ProgramBlackboardValueType::bool_;
    else if (change.value_type == "int64")
      row.value_type = link::ProgramBlackboardValueType::int64;
    else if (change.value_type == "float64")
      row.value_type = link::ProgramBlackboardValueType::float64;
    else if (change.value_type == "string")
      row.value_type = link::ProgramBlackboardValueType::string_;
    else
      return "referenced key '" + change.key + "' is not publishable";
    if (!change.value.has_value()) {
      row.kind = link::ValueKind::Null;  // An unset key is published as null.
    } else if (row.value_type == link::ProgramBlackboardValueType::bool_ && change.value->is_bool()) {
      row.kind = link::ValueKind::Bool;
      row.boolean = change.value->as_bool();
    } else if (row.value_type == link::ProgramBlackboardValueType::int64 && change.value->is_number()) {
      row.kind = link::ValueKind::Text;
      row.text = std::to_string(static_cast<std::int64_t>(change.value->as_number()));
    } else if (row.value_type == link::ProgramBlackboardValueType::float64 && change.value->is_number()) {
      row.kind = link::ValueKind::Number;
      row.number = change.value->as_number();
    } else if (row.value_type == link::ProgramBlackboardValueType::string_ && change.value->is_string()) {
      row.kind = link::ValueKind::Text;
      row.text = change.value->as_string();  // CanonicalValue strings are NFC.
    } else {
      return "referenced key '" + change.key + "' is not publishable";
    }
    rows[change.key] = std::move(row);
  }
  return std::nullopt;
}

PublicationFrame ValuePublisher::Frame(
    const link::ProgramBlackboardPublicationBody kind, const std::uint64_t sequence,
    const std::map<std::string, PublicationRow, std::less<>> &rows, const bool baseline) {
  PublicationFrame frame;
  frame.sequence = sequence;
  frame.generation = generation_;
  frame.baseline = baseline;
  frame.scope = scope_;
  frame.kind = kind;
  frame.rows.reserve(rows.size());
  for (const auto &[name, row] : rows) {
    static_cast<void>(name);
    frame.rows.push_back(row);  // Sorted by name.
  }
  return frame;
}

void PublicationRequest::Reserve(const std::size_t rows) {
  values_.reserve(rows);
  rows_.reserve(rows);
}

const OutgoingRequest &PublicationRequest::Build(const PublicationFrame &frame) {
  values_.clear();
  rows_.clear();
  for (const PublicationRow &row : frame.rows) {
    link::ValueIn &value = values_.emplace_back();
    value.kind = row.kind;
    value.boolean = row.boolean;
    value.number = row.number;
    value.text = row.text;
  }
  // `values_` is complete: its elements no longer move.
  for (std::size_t i = 0U; i < frame.rows.size(); ++i)
    rows_.push_back(link::ProgramBlackboardValueIn{frame.rows[i].name, frame.rows[i].value_type, &values_[i]});
  const auto decimal = [](std::array<char, 20U> &digits, const std::uint64_t value) {
    const auto written = std::to_chars(digits.data(), digits.data() + digits.size(), value);
    return std::string_view(digits.data(), static_cast<std::size_t>(written.ptr - digits.data()));
  };
  publication_ = link::ProgramBlackboardPublicationIn{};
  publication_.schema_version = link::ProgramBlackboardPublicationSchema::v2;
  publication_.claim_generation = frame.scope.claim_generation;
  publication_.program_run_id = frame.scope.program_run_id;
  publication_.program_binding_id = frame.scope.program_binding_id;
  publication_.active_publication_generation = frame.scope.active_publication_generation;
  publication_.cycle_generation = frame.scope.cycle_generation;
  publication_.message_sequence = decimal(message_sequence_, frame.sequence);
  switch (frame.kind) {
    case link::ProgramBlackboardPublicationBody::baseline:
      baseline_.values = {rows_.data(), rows_.size()};
      publication_.body = {frame.kind, &baseline_};
      break;
    case link::ProgramBlackboardPublicationBody::update:
      update_.values = {rows_.data(), rows_.size()};
      publication_.body = {frame.kind, &update_};
      break;
    default:  // `lost`: no value members (OD-499 (52))
      publication_.body = {link::ProgramBlackboardPublicationBody::lost, &lost_};
      break;
  }
  command_ = link::PublishProgramBbkeysCommandIn{};
  command_.attribution = AttributionOf(link::L1Request::values_publish_program_bbkeys);
  command_.request = &publication_;
  request_ = OutgoingRequest{};
  request_.frame = OutgoingRequest::L1{link::ElementIn{}, {link::L1Request::values_publish_program_bbkeys, &command_}};
  return request_;
}

std::vector<PublicationFrame> ValuePublisher::Start(
    const std::vector<PublishedChange> &baseline) {
  if (state_ != PublisherState::kUnstarted && state_ != PublisherState::kPending)
    return {};
  std::map<std::string, PublicationRow, std::less<>> rows;
  if (auto refusal = Rows(baseline, rows))
    return Latch(std::move(*refusal));
  if (rows.empty()) {
    // The union is empty: nothing to send (runtime.py: the qualified
    // catalog proves no global rule key).
    state_ = PublisherState::kRetired;
    return {};
  }
  current_ = rows;
  ++generation_;
  state_ = PublisherState::kBaselineSent;
  next_sequence_ = 2U;
  return {Frame(link::ProgramBlackboardPublicationBody::baseline, 1U, rows, true)};
}

std::vector<PublicationFrame> ValuePublisher::SourceReady(
    const std::vector<PublishedChange> &baseline) {
  if (state_ != PublisherState::kPending && state_ != PublisherState::kUnstarted)
    return {};
  return Start(baseline);
}

std::vector<PublicationFrame> ValuePublisher::CaptureUpdate(
    const std::vector<PublishedChange> &changes) {
  if (state_ == PublisherState::kRetired || state_ == PublisherState::kFaulted ||
      changes.empty())
    return {};
  std::map<std::string, PublicationRow, std::less<>> rows;
  if (auto refusal = Rows(changes, rows))
    return Latch(std::move(*refusal));
  for (const auto &[name, row] : rows)
    current_[name] = row;
  if (!capturing())
    return {};  // The source does not exist yet: the write only commits.
  if (next_sequence_ == kMaximumPublicationSequence)
    return Latch("BB publication sequence is exhausted");
  return {Frame(link::ProgramBlackboardPublicationBody::update, next_sequence_++, rows, false)};
}

std::vector<PublicationFrame> ValuePublisher::CaptureLevel(
    const std::vector<PublishedChange> &changes) {
  if (!capturing() || changes.empty())
    return {};
  std::map<std::string, PublicationRow, std::less<>> rows;
  if (auto refusal = Rows(changes, rows))
    return Latch(std::move(*refusal));
  std::erase_if(rows, [this](const auto &row) {
    const auto last = current_.find(row.first);
    return last != current_.end() && last->second == row.second;
  });
  if (rows.empty())
    return {};
  for (const auto &[name, row] : rows)
    current_[name] = row;
  if (next_sequence_ == kMaximumPublicationSequence)
    return Latch("BB publication sequence is exhausted");
  std::vector<PublicationFrame> frames{Frame(link::ProgramBlackboardPublicationBody::update, next_sequence_++, rows, false)};
  frames.front().level = true;
  return frames;
}

FrameOutcome ValuePublisher::OnResult(const PublicationFrame &frame,
                                      const link::L1ResultFrame &result,
                                      std::vector<PublicationFrame> &to_send) {
  if (frame.kind == link::ProgramBlackboardPublicationBody::lost) {
    const link::LinkError *error = result.error();
    loss_confirmed_ =
        error != nullptr && ErrorReason(*error) == kSourceLostReason;
    if (faults_ != nullptr)
      faults_->OnLossSettled(*this, loss_confirmed_);
    return FrameOutcome::kRecorded;
  }
  if (!capturing() || frame.generation != generation_)
    return FrameOutcome::kRecorded;  // Retired, lost, pending, or an older baseline's.
  if (const link::LinkError *error = result.error()) {
    if (frame.baseline && error->code()->string_view() == codes::kBbSourceNotReady) {
      // O20: the source stays pending, with no deadline; writes only commit
      // until the host's ready fact starts it again.
      state_ = PublisherState::kPending;
      next_sequence_ = 1U;
      return FrameOutcome::kRecorded;
    }
    auto frames = Latch("BB publication " + std::to_string(frame.sequence) +
                        " was not acknowledged: code=" + error->code()->str() +
                        " reason=" + ErrorReason(*error) + ": " + error->message()->str());
    to_send.insert(to_send.end(), frames.begin(), frames.end());
    return FrameOutcome::kLost;
  }
  const link::PublishProgramBbkeysReply *reply = result.value_as_values_publish_program_bbkeys();
  const bool accepted = reply != nullptr && reply->status() == link::BlackboardAckStatus::accepted;
  const bool superseded = reply != nullptr && reply->status() == link::BlackboardAckStatus::superseded;
  // kernel_client.py `publish_program_bbkeys`: `accepted` names this
  // frame's sequence and `superseded` names none; any other pairing is an
  // invalid reply, the source's loss.
  if ((accepted || superseded) && accepted != (reply->accepted_sequence() != nullptr)) {
    auto frames = Latch("BB publication " + std::to_string(frame.sequence) +
                        " reply is invalid: its status and accepted sequence disagree");
    to_send.insert(to_send.end(), frames.begin(), frames.end());
    return FrameOutcome::kLost;
  }
  if (superseded) {
    // Confirmed retirement of this occurrence by its replacement: no fault.
    state_ = PublisherState::kRetired;
    return FrameOutcome::kSuperseded;
  }
  if (!accepted || reply->source_epoch()->size() == 0U) {
    auto frames = Latch("BB publication " + std::to_string(frame.sequence) +
                        " reply has the wrong status or no source epoch");
    to_send.insert(to_send.end(), frames.begin(), frames.end());
    return FrameOutcome::kLost;
  }
  if (source_epoch_.has_value() && *source_epoch_ != reply->source_epoch()->string_view()) {
    auto frames = Latch("BB publication source epoch changed within the Run");
    to_send.insert(to_send.end(), frames.begin(), frames.end());
    return FrameOutcome::kLost;
  }
  source_epoch_ = reply->source_epoch()->str();
  if (frame.baseline) {
    baseline_accepted_ = true;
    state_ = PublisherState::kInstalled;
  }
  return FrameOutcome::kAccepted;
}

FrameOutcome ValuePublisher::OnUnknown(const PublicationFrame &frame,
                                       const std::string_view code,
                                       std::vector<PublicationFrame> &to_send) {
  if (frame.kind == link::ProgramBlackboardPublicationBody::lost) {
    loss_confirmed_ = false;
    if (faults_ != nullptr)
      faults_->OnLossSettled(*this, false);
    return FrameOutcome::kRecorded;
  }
  if (!capturing() || frame.generation != generation_)
    return FrameOutcome::kRecorded;
  auto frames = Latch("BB publication " + std::to_string(frame.sequence) +
                      " was not acknowledged: code=" + std::string(code));
  to_send.insert(to_send.end(), frames.begin(), frames.end());
  return FrameOutcome::kLost;
}

void ValuePublisher::Retire() {
  if (state_ != PublisherState::kFaulted)
    state_ = PublisherState::kRetired;
}

std::vector<PublicationFrame> ValuePublisher::Fail(std::string message) {
  return Latch(std::move(message));
}

std::vector<PublicationFrame> ValuePublisher::Latch(std::string message) {
  if (fault_.has_value() || state_ == PublisherState::kRetired)
    return {};
  fault_ = FaultError(std::move(message));
  state_ = PublisherState::kFaulted;
  std::vector<PublicationFrame> frames;
  if (!loss_declared_ && !current_.empty()) {
    // `_declare_lost`: one `lost` frame, next in this sender's order, is the
    // host's exact-sender loss; every rule input of this source then can't
    // watch. It carries no values.
    loss_declared_ = true;
    frames.push_back(Frame(link::ProgramBlackboardPublicationBody::lost, next_sequence_, {}, false));
  }
  if (faults_ != nullptr)
    faults_->OnPublicationFault(*this, *fault_);
  return frames;
}

}  // namespace manyforge::program_engine
