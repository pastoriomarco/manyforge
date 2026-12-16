// OD-547 (1): the observation-owner refusal keeps one History record, the
// ProgramRun error whole with its reference; this proves the record fits the
// History payload ceiling at the schema's maxima and holds every candidate.

#include "execution_host_history_record.hpp"

#include <manyforge_content_identity/canonical_value.hpp>
#include <manyforge_core/types/typed_error.hpp>
#include <manyforge_link_schema/error_details_generated.h>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/history_record.hpp>

#include <flatbuffers/flatbuffers.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace fb = flatbuffers;
namespace lk = manyforge::link;
namespace sj = manyforge::link::schema_json;
using manyforge::roboplan_backend::host_detail::HostHistoryRecord;
using sj::FieldKind;

/// The schema descriptors' largest value of a table: every member present,
/// every string and vector at its capacity, every string of escape-heavy
/// bytes (each canonical-JSON byte as `\u00XX`), every enum at its longest
/// name, every scalar at a long extreme, every union at its largest arm.
/// Arms with a runtime capacity have no constant maximum; they are skipped
/// where an arm is chosen and named in `skipped`.
class Maximal {
public:
  std::vector<std::string> skipped;

  fb::uoffset_t Table(fb::FlatBufferBuilder &b, const int index, const int depth,
                      const std::optional<std::uint8_t> forced_arm = std::nullopt) {
    const auto &t = sj::Descriptors().tables[index];
    EXPECT_LT(depth, kMaxDepth) << t.name;
    EXPECT_EQ(t.struct_bytes, 0U) << t.name;
    struct Ref {
      std::uint16_t voffset;
      fb::uoffset_t offset;
    };
    struct Scalar {
      std::uint16_t voffset;
      FieldKind kind;
      std::int64_t enum_value;
      bool is_enum;
    };
    std::vector<Ref> refs;
    std::vector<Scalar> scalars;
    for (std::size_t i = 0; i < t.count; ++i) {
      const auto &f = t.fields[i];
      if ((f.flags & sj::kVector) != 0U) {
        const auto n = Bound(f.capacity, t.name, f.json);
        switch (f.kind) {
          case FieldKind::kString: {
            std::vector<std::string> items;
            for (std::size_t k = 0; k < n; ++k) items.push_back(Text(Bound(f.string_capacity, t.name, f.json)));
            refs.push_back({f.voffset, b.CreateVectorOfStrings(items).o});
            break;
          }
          case FieldKind::kTable: {
            std::vector<fb::Offset<fb::Table>> items;
            for (std::size_t k = 0; k < n; ++k) items.emplace_back(Table(b, f.ref, depth + 1));
            refs.push_back({f.voffset, b.CreateVector(items).o});
            break;
          }
          case FieldKind::kUnion: {
            std::vector<std::uint8_t> types;
            std::vector<fb::Offset<fb::Table>> values;
            for (std::size_t k = 0; k < n; ++k) {
              const auto [type, value] = Arm(b, f, depth, std::nullopt);
              types.push_back(type);
              values.emplace_back(value);
            }
            refs.push_back({static_cast<std::uint16_t>(f.voffset - 2), b.CreateVector(types).o});
            refs.push_back({f.voffset, b.CreateVector(values).o});
            break;
          }
          case FieldKind::kEnum: {
            const auto &e = sj::Descriptors().enums[f.ref];
            refs.push_back({f.voffset, ScalarVector(b, e.underlying, LongestEnumValue(e), true, n)});
            break;
          }
          default:
            EXPECT_NE(f.kind, FieldKind::kStruct) << t.name << "." << f.json;
            refs.push_back({f.voffset, ScalarVector(b, f.kind, 0, false, n)});
        }
        continue;
      }
      switch (f.kind) {
        case FieldKind::kString:
          refs.push_back({f.voffset, b.CreateString((f.flags & sj::kJsonText) != 0U
                                                        ? "\"" + std::string(Bound(f.capacity, t.name, f.json) - 2U, 'x') + "\""
                                                        : Text(Bound(f.capacity, t.name, f.json)))
                                         .o});
          break;
        case FieldKind::kTable:
          refs.push_back({f.voffset, Table(b, f.ref, depth + 1)});
          break;
        case FieldKind::kUnion: {
          const auto [type, value] = Arm(b, f, depth, forced_arm);
          scalars.push_back({static_cast<std::uint16_t>(f.voffset - 2), FieldKind::kU8, type, true});
          refs.push_back({f.voffset, value});
          break;
        }
        case FieldKind::kEnum: {
          const auto &e = sj::Descriptors().enums[f.ref];
          scalars.push_back({f.voffset, e.underlying, LongestEnumValue(e), true});
          break;
        }
        default:
          scalars.push_back({f.voffset, f.kind, 0, false});
      }
    }
    const auto start = b.StartTable();
    for (const auto &r : refs) b.AddOffset(r.voffset, fb::Offset<void>(r.offset));
    for (const auto &s : scalars) AddScalar(b, s.voffset, s.kind, s.enum_value, s.is_enum);
    return b.EndTable(start);
  }

private:
  static constexpr int kMaxDepth = 8;
  static constexpr std::int64_t kSafe = 9007199254740991;
  unsigned counter_{0U};
  bool unbounded_{false};

  std::size_t Bound(const std::uint32_t capacity, const char *table, const char *field) {
    if (capacity != sj::kNoCapacity) return capacity;
    unbounded_ = true;
    unbounded_where_ = std::string(table) + "." + field;
    return 1U;
  }
  std::string unbounded_where_;

  /// `bytes` bytes, distinct from every other (map keys), each byte a
  /// control character canonical JSON writes as six.
  std::string Text(const std::size_t bytes) {
    std::string s(bytes, '\x01');
    const auto tag = std::to_string(counter_++);
    if (tag.size() <= bytes) s.replace(bytes - tag.size(), tag.size(), tag);
    return s;
  }

  static std::int64_t LongestEnumValue(const sj::EnumDesc &e) {
    std::size_t best = 0;
    for (std::size_t i = 1; i < e.count; ++i)
      if (std::strlen(e.values[i].json) > std::strlen(e.values[best].json)) best = i;
    return e.values[best].value;
  }

  template <class T>
  static T Extreme(const FieldKind kind, const std::int64_t enum_value, const bool is_enum) {
    if (is_enum) return static_cast<T>(enum_value);
    switch (kind) {
      case FieldKind::kBool: return static_cast<T>(0);
      case FieldKind::kI64: return static_cast<T>(-kSafe);
      case FieldKind::kU64: return static_cast<T>(kSafe);
      case FieldKind::kF32: return static_cast<T>(-std::numeric_limits<float>::max());
      case FieldKind::kF64: return static_cast<T>(-std::numeric_limits<double>::max());
      default:
        return std::numeric_limits<T>::is_signed ? std::numeric_limits<T>::lowest() : std::numeric_limits<T>::max();
    }
  }

  template <class F>
  static auto Dispatch(const FieldKind kind, F &&f) {
    switch (kind) {
      case FieldKind::kBool: case FieldKind::kU8: return f(std::uint8_t{});
      case FieldKind::kI8: return f(std::int8_t{});
      case FieldKind::kI16: return f(std::int16_t{});
      case FieldKind::kU16: return f(std::uint16_t{});
      case FieldKind::kI32: return f(std::int32_t{});
      case FieldKind::kU32: return f(std::uint32_t{});
      case FieldKind::kI64: return f(std::int64_t{});
      case FieldKind::kU64: return f(std::uint64_t{});
      case FieldKind::kF32: return f(float{});
      default: return f(double{});
    }
  }

  static void AddScalar(fb::FlatBufferBuilder &b, const std::uint16_t voffset, const FieldKind kind,
                        const std::int64_t enum_value, const bool is_enum) {
    Dispatch(kind, [&](auto zero) {
      using T = decltype(zero);
      b.AddElement<T>(voffset, Extreme<T>(kind, enum_value, is_enum), zero);
    });
  }

  static fb::uoffset_t ScalarVector(fb::FlatBufferBuilder &b, const FieldKind kind, const std::int64_t enum_value,
                                    const bool is_enum, const std::size_t n) {
    return Dispatch(kind, [&](auto zero) {
      using T = decltype(zero);
      return b.CreateVector(std::vector<T>(n, Extreme<T>(kind, enum_value, is_enum))).o;
    });
  }

  /// The union's `forced` arm, else its largest arm with a constant maximum.
  std::pair<std::uint8_t, fb::uoffset_t> Arm(fb::FlatBufferBuilder &b, const sj::FieldDesc &f, const int depth,
                                             const std::optional<std::uint8_t> forced) {
    const auto &u = sj::Descriptors().enums[f.ref];
    std::size_t best = 0;
    std::size_t best_bytes = 0;
    for (std::size_t i = 1; i < u.count; ++i) {
      if (forced) {
        if (u.values[i].value == *forced) best = i;
        continue;
      }
      const bool outer = unbounded_;
      unbounded_ = false;
      fb::FlatBufferBuilder probe;
      probe.ForceDefaults(true);
      probe.Finish(fb::Offset<fb::Table>(Table(probe, u.values[i].table, depth + 1)));
      const auto bytes =
          manyforge::content_identity::canonical_json(
              sj::ToCanonicalValue(fb::GetRoot<fb::Table>(probe.GetBufferPointer()), u.values[i].table))
              .size() +
          std::strlen(u.values[i].json);
      if (unbounded_) {
        skipped.push_back(std::string(u.values[i].json) + " (" + unbounded_where_ + ")");
      } else if (bytes > best_bytes) {
        best = i;
        best_bytes = bytes;
      }
      unbounded_ = outer;
    }
    EXPECT_NE(best, 0U) << u.name;
    const auto type = static_cast<std::uint8_t>(u.values[best].value);
    const bool outer = unbounded_;
    const auto value = Table(b, u.values[best].table, depth + 1);
    EXPECT_FALSE(unbounded_ && !outer) << u.name << " arm " << u.values[best].json << ": " << unbounded_where_;
    return {type, value};
  }
};

// OD-547 (1): the observation-owner refusal is kept in one History record,
// the ProgramRun error whole. The error at its schema maxima (external text,
// a cause) with the reference: within History's payload ceiling.
TEST(HostHistoryRecord, OneProgramRunErrorAtItsSchemaMaximaFitsOneRecord) {
  Maximal maximal;
  fb::FlatBufferBuilder b;
  b.ForceDefaults(true);
  b.Finish(fb::Offset<lk::LinkError>(maximal.Table(
      b, sj::TableIndex("LinkError"), 0, static_cast<std::uint8_t>(lk::ErrorDetails::program_run))));
  manyforge::core::ErrorDTO error;
  fb::GetRoot<lk::LinkError>(b.GetBufferPointer())->UnPackTo(&error);
  ASSERT_EQ(error.details.type, lk::ErrorDetails::program_run);
  ASSERT_NE(error.external_text, nullptr);
  ASSERT_NE(error.cause, nullptr);
  manyforge::core::ErrorReference reference;
  reference.writer_epoch = std::numeric_limits<std::uint64_t>::max();
  reference.sequence = std::numeric_limits<std::uint64_t>::max();
  const auto payload = HostHistoryRecord::Payload("kernel", error, reference);
  const auto bytes = manyforge::content_identity::canonical_json(payload).size();
  std::cout << "program_run: " << bytes << " B; ceiling "
            << manyforge::private_stream::history::kMaximumHistorianPayloadBytes << " B\n";
  EXPECT_LE(bytes, manyforge::private_stream::history::kMaximumHistorianPayloadBytes);
}

// The one record of a ProgramRun error holds every candidate (not the lean
// first), and the reference both on the error it holds and at its top level.
TEST(HostHistoryRecord, TheProgramRunRecordHoldsAllCandidatesAndTheReference) {
  lk::ErrorDetailsProgramRunT run;
  for (int i = 0; i < 12; ++i) {
    auto item = std::make_unique<lk::ErrorDetailsProgramRunCandidatesItemT>();
    item->component_id = "component_" + std::to_string(i);
    item->command_target_id = "target_" + std::to_string(i);
    item->phase = lk::ErrorDetailsProgramRunCandidatesItemPhase::observation_channel_missing;
    run.candidates.push_back(std::move(item));
  }
  auto error = manyforge::core::MakeError("execution_target_observation_unavailable",
                                          lk::ErrorReason::observation_owner_missing, std::move(run));
  error.producer = "kernel";
  manyforge::core::ErrorReference reference;
  reference.writer_epoch = 0xabcdefU;
  reference.sequence = 7U;
  manyforge::core::SetReference(error, reference);
  std::vector<std::optional<manyforge::core::ErrorDTO>> steps(12);
  steps[3] = manyforge::core::MakeError("invalid_request", lk::ErrorReason::observation_owner_missing);
  steps[9] = manyforge::core::MakeError("scene_object");
  const auto payload = HostHistoryRecord::Payload("kernel", error, reference, steps);
  const auto *step_list = payload.find_object_member("step_errors");
  ASSERT_NE(step_list, nullptr);
  ASSERT_EQ(step_list->as_array().size(), 2U);  // Present steps only, whole, by index.
  EXPECT_EQ(step_list->as_array()[0].find_object_member("index")->as_number(), 3.0);
  EXPECT_EQ(step_list->as_array()[1].find_object_member("error")->find_object_member("code")->as_string(),
            "scene_object");
  const auto *top = payload.find_object_member("error_reference");
  ASSERT_NE(top, nullptr);
  EXPECT_EQ(top->as_string(), manyforge::core::ErrorReferenceText(reference));
  const auto *kept = payload.find_object_member("error");
  ASSERT_NE(kept, nullptr);
  const auto *carried = kept->find_object_member("reference");
  ASSERT_NE(carried, nullptr);
  EXPECT_NE(carried->find_object_member("sequence"), nullptr);
  EXPECT_NE(carried->find_object_member("writer_epoch"), nullptr);
  const auto *details = kept->find_object_member("details");
  ASSERT_NE(details, nullptr);
  const auto *candidates = details->find_object_member("candidates");
  ASSERT_NE(candidates, nullptr);
  EXPECT_EQ(candidates->as_array().size(), 12U);
  EXPECT_EQ(details->find_object_member("candidates_total"), nullptr);  // The record is whole.
}

}  // namespace
