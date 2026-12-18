#pragma once

// Request keys (manyforge_behavior/request_keys.py): the 16-byte identity of
// one request, carried unchanged to the Kernel ledgers and records; on the
// wire exactly 32 lowercase hexadecimal characters. The Kernel's durable
// `request_key` stays the operation's identity in records (contract §1); the
// engine never resends by key (OD-405).
//
// Byte 0 holds the class (bits 7-6) and the part (bits 5-0), bytes 1-7 the
// origin (56 bits, big-endian), bytes 8-15 the sequence (64 bits,
// big-endian). Class 2 (Program) keys are deterministic: origin the run
// number, sequence the attempt number times 2^16 plus the phase code.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace manyforge::program_engine {

enum class KeyClass : std::uint8_t { kWebsocket = 0, kInternal = 1, kProgram = 2, kHttpClient = 3 };

/// Origins of class 1 keys (request_keys.py `Minter`).
enum class KeyMinter : std::uint8_t { kManager = 1, kComposer = 2, kKernel = 3, kRunner = 4, kHeadless = 5,
                                       kExecutionHost = 6 };

/// Phase codes of class 2 keys (request_keys.py `Phase`); never reused.
enum class KeyPhase : std::uint16_t {
  kProgramNode = 1,
  kMove = 2,
  kPickPlaceSequence = 3,
  kPickPlaceApproachMove = 4,
  kPickPlaceDescendMove = 5,
  kPickPlaceToolMove = 6,
  kPickPlaceRetreatMove = 7,
  kPickPlaceApproach = 8,
  kPickPlaceDescend = 9,
  kPickPlaceTool = 10,
  kPickPlaceRetreat = 11,
  kProgramControl = 12,
  kProgramIoWatch = 13,
  kProgramClose = 15,
  kPneumaticClose = 16,
  kAutomaticRetry = 17,
  // Reserved for the model receiver's scene-selection build (one per node
  // attempt; its History summary's `selection_build_id`, OD-642). Never
  // reuse for another action.
  kAssistantTask = 18,
};

/// The wire form of (class, origin, sequence, part); nullopt when a field
/// does not fit (origin 56 bits, part 6 bits).
[[nodiscard]] std::optional<std::string> FormatRequestKey(KeyClass key_class,
                                                          std::uint64_t origin,
                                                          std::uint64_t sequence,
                                                          std::uint8_t part = 0U);

/// The class 2 key of (run, attempt, phase): nullopt for run 0, attempt 0 or
/// an attempt number of 2^48 or more.
[[nodiscard]] std::optional<std::string> ProgramKey(std::uint64_t run_number,
                                                    std::uint64_t attempt_number,
                                                    std::uint16_t phase,
                                                    std::uint8_t part = 0U);

/// The same key with another part number (request_keys.py `with_part`):
/// nullopt when `key` is not 32 lowercase hex characters or `part` does not
/// fit 6 bits.
[[nodiscard]] std::optional<std::string> WithKeyPart(std::string_view key, std::uint8_t part);

/// The engine's class 1 keys (minter `RUNNER`, the role it serves): one
/// counter from 1 per application start. On the event loop; no lock.
class RunnerKeyMinter {
 public:
  [[nodiscard]] std::string Next();

 private:
  std::uint64_t next_{1U};
};

}  // namespace manyforge::program_engine
