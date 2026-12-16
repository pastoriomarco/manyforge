#pragma once

// The urgent-control link (OD-541): one anonymous SOCK_SEQPACKET socketpair
// per producer (the Manager, the Headless API, the Program engine) to the
// execution host, made by the Manager before its children start; no named
// socket, no reattach. One UrgentFrame (manyforge_link_schema
// urgent_control.fbs, file identifier "MFUC") per datagram, never split into
// packets: a datagram longer than kMaxUrgentFrameBytes is a peer defect
// (read with one `recv(MSG_DONTWAIT | MSG_TRUNC)`, C21). Hello once, first
// frame, both directions (link contract §8.1, C22); then requests (producer
// -> host) and replies (host -> producer), correlated by `request_seq`.
//
// Transport, not core: no ROS and no manyforge_core.

#include <cstddef>

namespace manyforge::urgent_link {

/// The largest urgent frame either side sends or reads (one datagram).
// The schema's one frame bound (urgent_control.fbs `request_bytes` /
// `answer_bytes`), the same value the host reader `mf_urgent_links` reads with.
inline constexpr std::size_t kMaxUrgentFrameBytes = 16384U;

/// The envelope around a request's nested execution command: the
/// UrgentFrame and UrgentRequest tables, the engine's correlation, the
/// vector's length, alignment and Finish's identifier and root offset.
inline constexpr std::size_t kUrgentEnvelopeBytes = 256U;

/// The most bytes of one request's nested execution command.
inline constexpr std::size_t kMaxUrgentCommandBytes = kMaxUrgentFrameBytes - kUrgentEnvelopeBytes;

}  // namespace manyforge::urgent_link
