#include "manyforge_program_engine/value_publication.hpp"

#include <manyforge_core/types/error_catalog.generated.hpp>

#include <utility>

namespace manyforge::program_engine {
namespace {

namespace codes = core::error_codes;

constexpr std::size_t kMaximumFaultMessageBytes = 1024U;

[[nodiscard]] CanonicalValue Number(const std::uint64_t value) {
  return content_identity::nonnegative_int64_value(static_cast<std::int64_t>(value));
}

[[nodiscard]] CanonicalValue OptionalNumber(const std::optional<std::uint64_t> value) {
  return value.has_value() ? Number(*value) : CanonicalValue();
}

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
  TypedError error;
  error.code = std::string(codes::kProgramBbkeyPublicationFailed);
  error.message = std::move(message);
  return error;
}

[[nodiscard]] std::string ErrorReason(const engine_link::LinkError &error) {
  for (const auto &[name, value] : error.details)
    if (name == "reason" && value.is_string())
      return value.as_string();
  return {};
}

}  // namespace

FactKey ValueSourceReadyKey(const RunId program_run_id) {
  return MakeFactKey(std::string(kValueSourceReadyFact),
                     {{"program_run_id", Number(program_run_id)}});
}

ValuePublisher::ValuePublisher(PublicationScope scope,
                               const std::uint64_t source_ordinal,
                               PublicationFaultSink *faults)
    : scope_(std::move(scope)), source_ordinal_(source_ordinal), faults_(faults) {}

std::optional<std::string> ValuePublisher::Rows(
    const std::vector<PublishedChange> &changes,
    std::map<std::string, CanonicalValue> &rows) const {
  // bbkey_publication.py `_row`.
  for (const auto &change : changes) {
    CanonicalValue wire;
    if (!change.value.has_value()) {
      wire = CanonicalValue();  // An unset key is published as null.
    } else if (change.value_type == "bool" && change.value->is_bool()) {
      wire = *change.value;
    } else if (change.value_type == "int64" && change.value->is_number()) {
      const double number = change.value->as_number();
      wire = CanonicalValue(std::to_string(static_cast<std::int64_t>(number)));
    } else if (change.value_type == "float64" && change.value->is_number()) {
      wire = *change.value;
    } else if (change.value_type == "string" && change.value->is_string()) {
      wire = *change.value;  // CanonicalValue strings are NFC.
    } else {
      return "referenced key '" + change.key + "' is not publishable";
    }
    rows[change.key] = CanonicalValue(CanonicalValue::Object{
        {"name", CanonicalValue(change.key)},
        {"value", std::move(wire)},
        {"value_type", CanonicalValue(change.value_type)},
    });
  }
  return std::nullopt;
}

PublicationFrame ValuePublisher::Frame(
    const std::string_view kind, const std::uint64_t sequence,
    const std::map<std::string, CanonicalValue> &rows, const bool baseline) {
  CanonicalValue::Array values;
  values.reserve(rows.size());
  for (const auto &[name, row] : rows) {
    static_cast<void>(name);
    values.push_back(row);  // Sorted by name.
  }
  PublicationFrame frame;
  frame.sequence = sequence;
  frame.generation = generation_;
  frame.baseline = baseline;
  frame.request.element = {{"kind", CanonicalValue("values")}};
  frame.request.command = std::string(kPublicationCommand);
  frame.request.members = {
      {"schema_version", CanonicalValue(std::string(kPublicationSchema))},
      {"claim_generation", OptionalNumber(scope_.claim_generation)},
      {"program_run_id", OptionalNumber(scope_.program_run_id)},
      {"program_binding_id", CanonicalValue(scope_.program_binding_id)},
      {"active_publication_generation",
       Number(scope_.active_publication_generation)},
      {"cycle_generation", Number(scope_.cycle_generation)},
      {"kind", CanonicalValue(std::string(kind))},
      {"message_sequence", CanonicalValue(std::to_string(sequence))},
      {"previous_sequence", CanonicalValue(std::to_string(sequence - 1U))},
      {"values", CanonicalValue(std::move(values))},
  };
  return frame;
}

std::vector<PublicationFrame> ValuePublisher::Start(
    const std::vector<PublishedChange> &baseline) {
  if (state_ != PublisherState::kUnstarted && state_ != PublisherState::kPending)
    return {};
  std::map<std::string, CanonicalValue> rows;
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
  return {Frame("baseline", 1U, rows, true)};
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
  std::map<std::string, CanonicalValue> rows;
  if (auto refusal = Rows(changes, rows))
    return Latch(std::move(*refusal));
  for (const auto &[name, row] : rows)
    current_[name] = row;
  if (!capturing())
    return {};  // The source does not exist yet: the write only commits.
  if (next_sequence_ == kMaximumPublicationSequence)
    return Latch("BB publication sequence is exhausted");
  return {Frame("update", next_sequence_++, rows, false)};
}

FrameOutcome ValuePublisher::OnResult(const PublicationFrame &frame,
                                      const engine_link::Result &result,
                                      std::vector<PublicationFrame> &to_send) {
  if (frame.loss_declaration) {
    const auto *error = std::get_if<engine_link::LinkError>(&result.outcome);
    loss_confirmed_ =
        error != nullptr && ErrorReason(*error) == kSequenceGapReason;
    if (faults_ != nullptr)
      faults_->OnLossSettled(*this, loss_confirmed_);
    return FrameOutcome::kRecorded;
  }
  if (!capturing() || frame.generation != generation_)
    return FrameOutcome::kRecorded;  // Retired, lost, pending, or an older baseline's.
  if (const auto *error = std::get_if<engine_link::LinkError>(&result.outcome)) {
    if (frame.baseline && error->code == codes::kBbSourceNotReady) {
      // O20: the source stays pending, with no deadline; writes only commit
      // until the host's ready fact starts it again.
      state_ = PublisherState::kPending;
      next_sequence_ = 1U;
      return FrameOutcome::kRecorded;
    }
    auto frames = Latch("BB publication " + std::to_string(frame.sequence) +
                        " was not acknowledged: code=" + error->code +
                        " reason=" + ErrorReason(*error) + ": " + error->message);
    to_send.insert(to_send.end(), frames.begin(), frames.end());
    return FrameOutcome::kLost;
  }
  const auto &value = std::get<CanonicalValue::Object>(result.outcome);
  const CanonicalValue *status = nullptr;
  const CanonicalValue *epoch = nullptr;
  for (const auto &[name, member] : value) {
    if (name == "status")
      status = &member;
    else if (name == "source_epoch")
      epoch = &member;
  }
  const bool accepted = status != nullptr && status->is_string() &&
                        status->as_string() == "accepted";
  const bool superseded = status != nullptr && status->is_string() &&
                          status->as_string() == "superseded";
  // kernel_client.py `publish_program_bbkeys`: `accepted` names this
  // frame's sequence and `superseded` names none; any other pairing is an
  // invalid reply, the source's loss.
  const CanonicalValue *sequence = nullptr;
  for (const auto &[name, member] : value)
    if (name == "accepted_sequence")
      sequence = &member;
  if ((accepted || superseded) && accepted != (sequence != nullptr && !sequence->is_null())) {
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
  if (!accepted || epoch == nullptr || !epoch->is_string() ||
      epoch->as_string().empty()) {
    auto frames = Latch("BB publication " + std::to_string(frame.sequence) +
                        " reply has the wrong status or no source epoch");
    to_send.insert(to_send.end(), frames.begin(), frames.end());
    return FrameOutcome::kLost;
  }
  if (source_epoch_.has_value() && *source_epoch_ != epoch->as_string()) {
    auto frames = Latch("BB publication source epoch changed within the Run");
    to_send.insert(to_send.end(), frames.begin(), frames.end());
    return FrameOutcome::kLost;
  }
  source_epoch_ = epoch->as_string();
  if (frame.baseline) {
    baseline_accepted_ = true;
    state_ = PublisherState::kInstalled;
  }
  return FrameOutcome::kAccepted;
}

FrameOutcome ValuePublisher::OnUnknown(const PublicationFrame &frame,
                                       const std::string_view code,
                                       std::vector<PublicationFrame> &to_send) {
  if (frame.loss_declaration) {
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
    // `_declare_lost`: one update with a sequence gap is the host's
    // exact-sender loss; every rule input of this source then can't watch.
    loss_declared_ = true;
    const auto first = current_.begin();
    std::map<std::string, CanonicalValue> rows{{first->first, first->second}};
    PublicationFrame declaration =
        Frame("update", kMaximumPublicationSequence, rows, false);
    declaration.loss_declaration = true;
    frames.push_back(std::move(declaration));
  }
  if (faults_ != nullptr)
    faults_->OnPublicationFault(*this, *fault_);
  return frames;
}

}  // namespace manyforge::program_engine
