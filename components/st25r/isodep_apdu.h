#pragma once

// ISO 14443-4 (ISO-DEP) APDU exchange with block chaining in both directions.
//
// Why this exists
// ---------------
// isodep_wtx.h used to handle only the single-frame case: one I-Block out, one
// I-Block back, with S(WTX) waits in between. That covers NDEF reads and short
// SELECT/READ BINARY APDUs.
//
// It does not cover longer exchanges. Certificate exchanges, signed
// challenges and other application protocols on top of ISO 7816-4 send
// commands and receive answers well past a single ISO-DEP frame (a 135-byte
// command was the case that prompted this). Both directions have to chain:
// the reader splits a long command across several I-Blocks, and the card
// splits a long response back the same way (ISO 14443-4 section 7.5.2).
//
// Contract
// --------
//  * `tx` is a callable with signature:
//        bool tx(const uint8_t *frame, uint8_t frame_len,
//                uint8_t *raw_resp, uint8_t &raw_len)
//    It returns true on success and writes the raw frame received from the
//    PICC (including the leading PCB) into raw_resp/raw_len. It returns false
//    when no good frame arrived: with raw_len 0 if nothing was received at
//    all, and with raw_len non-zero if a frame arrived damaged (CRC, parity or
//    framing error). It must never return true for a damaged frame: the error
//    recovery below depends on it, and a truncated frame read as a good block
//    corrupts the assembled answer. A single frame is
//    never more than 255 bytes, so uint8_t lengths are correct here even though
//    the assembled APDU either side can be much longer. It is taken by
//    reference: a stateful callable passed by value would have its state
//    silently discarded between frames.
//
//  * `block_number_io` is the caller's persistent block-number bit, toggled per
//    ISO 14443-4 rule B: toggle on receipt of an I-Block or R(ACK) carrying the
//    current block number, before sending anything else.
//
//  * `fsc` is the PICC's maximum frame size in bytes, taken from the ATS. The
//    largest payload we can put in one frame is fsc - 3: one PCB byte and the
//    two CRC bytes. We never use DID or NAD, so nothing further is deducted.
//
//  * `resp_capacity` bounds the assembled response. Overrun returns false
//    rather than truncating, because a silently short APDU response is far
//    worse than a failed exchange.
//
// Block numbering, and why receive is permissive
// ----------------------------------------------
// We drive our own block number strictly by the toggle rule. We do not reject
// a received I-Block whose block number disagrees; it is accepted as is.
// Phone card emulation has been observed to be looser about this than the
// standard reads. Being strict buys conformance we cannot use and costs taps
// that should have worked.
//
// Deliberately not implemented
// ----------------------------
//  * DID and NAD. Single tag in the field, no addressing needed.
//  * S(DESELECT) is recognised and treated as a hard stop, not answered.

#include <cstdint>
#include <cstddef>
#include <cstring>

namespace esphome {
namespace st25r {

// How long a card may keep the reader waiting with S(WTX), per command.
//
// This is a time budget and not a count, on purpose. How many S(WTX) a card
// sends for the same work depends on the coupling: a weak field or a small
// antenna slows the card down and it asks more often. A Java Card applet doing
// public key work has been logged asking for 14 in one exchange (about 560 ms
// in total) on one reader, and the same card can ask for several times that on
// another. A count that suits one antenna cuts the card off on the next; a few
// seconds of patience suits both.
//
// The budget runs from the start of the command to the moment an S(WTX)
// request arrives. A request inside the budget is granted, one outside it ends
// the exchange. The wait that was last granted is still bounded by the frame
// timeout below us, so the worst case is the budget plus one frame timeout.
//
// It only bounds waiting the card asks for. A command that needs no S(WTX) is
// never cut off by it, however long its frames take.
static constexpr uint32_t kIsodepWtxBudgetMs = 5000;

// Backstop for the time budget: a clock that never advances, or a card that
// answers S(WTX) as fast as the reader can grant it, must still end. At about
// 2.5 ms for the shortest possible grant and request, 5 s is 2000 of them.
static constexpr uint16_t kIsodepWtxRunawayWaits = 4096;

// The limit when the caller has no clock: this many S(WTX) waits in a row, per
// frame. That is the host tests and nothing that talks to a real card; a
// reader should pass a clock to isodep_exchange_apdu() and get the budget
// above. Kept at 40, which is where the count stood before the budget existed.
static constexpr uint8_t kIsodepMaxWtxWaits = 40;

// Error recovery frames (R(NAK), or R(ACK) while the card chains) sent for one
// frame of ours before the exchange is given up. See isodep_send_and_settle().
static constexpr uint8_t kIsodepMaxRecoveries = 3;
// Of those, how many may follow complete silence. Each one costs a whole frame
// timeout, and silence usually means the card has gone.
static constexpr uint8_t kIsodepMaxSilentRecoveries = 1;

// Guard against a PICC that chains without ever terminating.
static constexpr uint16_t kIsodepMaxBlocks = 256;

// Largest single frame we build or receive. The transceive layer below us
// carries uint8_t lengths, so 255 is the hard ceiling regardless of FSC.
static constexpr size_t kIsodepMaxFrame = 256;

// PCB bit patterns, ISO 14443-4 section 7.1.
static constexpr uint8_t kPcbIBlockBase = 0x02;   // 000x xx1x
static constexpr uint8_t kPcbChaining = 0x10;
static constexpr uint8_t kPcbRAckBase = 0xA2;     // 101x xx1x, bit 4 clear
static constexpr uint8_t kPcbRNakBase = 0xB2;     // 101x xx1x, bit 4 set
static constexpr uint8_t kPcbSWtxResponse = 0xF2;
static constexpr uint8_t kPcbSDeselect = 0xC2;

/// FSC lookup from the 4-bit FSCI in ATS byte T0. ISO 14443-4 table 5.
/// Values above 8 are RFU and are clamped to 256.
inline uint16_t isodep_fsc_from_fsci(uint8_t fsci) {
  static const uint16_t kTable[9] = {16, 24, 32, 40, 48, 64, 96, 128, 256};
  return fsci < 9 ? kTable[fsci] : 256;
}

/// Pull FSC out of an ATS. Returns the ISO default of 32 bytes when the ATS is
/// too short to carry T0, which is legal and means "assume the minimum".
inline uint16_t isodep_parse_ats_fsc(const uint8_t *ats, uint8_t ats_len) {
  if (ats == nullptr || ats_len < 2) {
    return 32;
  }
  return isodep_fsc_from_fsci(static_cast<uint8_t>(ats[1] & 0x0F));
}

/// Largest INF payload that fits one frame at this FSC: PCB plus two CRC bytes
/// come off the top. Also clamped so we never build a frame the uint8_t-length
/// transceive layer beneath cannot describe.
inline size_t isodep_max_payload(uint16_t fsc) {
  size_t p = (fsc > 3) ? static_cast<size_t>(fsc - 3) : 1;
  if (p > kIsodepMaxFrame - 1) {
    p = kIsodepMaxFrame - 1;
  }
  return p;
}

/// Result of one raw frame classification, so the send and receive phases can
/// share the S(WTX) handling without duplicating the PCB decode.
enum class IsodepFrameKind : uint8_t {
  IBlock,
  IBlockChaining,
  RAck,
  SWtxRequest,
  Deselect,
  Unusable,
};

inline IsodepFrameKind isodep_classify(const uint8_t *raw, uint8_t raw_len) {
  if (raw == nullptr || raw_len < 1) {
    return IsodepFrameKind::Unusable;
  }
  const uint8_t pcb = raw[0];

  // S-Block: bits 7,6 = 11.
  if ((pcb & 0xC0) == 0xC0) {
    // S(WTX) request: bits 5,4 = 11, one INF byte carrying WTXM.
    if ((pcb & 0x30) == 0x30 && raw_len >= 2) {
      return IsodepFrameKind::SWtxRequest;
    }
    if ((pcb & 0x30) == 0x00) {
      return IsodepFrameKind::Deselect;
    }
    return IsodepFrameKind::Unusable;
  }

  // R-Block: bits 7,6 = 10. Bit 4 clear is ACK, set is NAK.
  if ((pcb & 0xC0) == 0x80) {
    return (pcb & kPcbChaining) ? IsodepFrameKind::Unusable : IsodepFrameKind::RAck;
  }

  // I-Block: bits 7,6 = 00.
  return (pcb & kPcbChaining) ? IsodepFrameKind::IBlockChaining : IsodepFrameKind::IBlock;
}

/// S(WTX) policy for a caller with no clock: a count of waits in a row, reset
/// at the start of every frame.
struct IsodepWtxCountLimit {
  uint8_t waits = 0;
  void begin_frame() { this->waits = 0; }
  bool allow_wait() {
    if (this->waits >= kIsodepMaxWtxWaits) {
      return false;
    }
    ++this->waits;
    return true;
  }
};

/// S(WTX) policy for a reader: a time budget for the whole command. `Now` is a
/// callable returning milliseconds as uint32_t; it may wrap.
template <typename Now>
struct IsodepWtxTimeBudget {
  Now &now;
  uint32_t budget_ms;
  uint32_t started_ms;
  uint16_t waits;

  IsodepWtxTimeBudget(Now &clock, uint32_t budget)
      : now(clock), budget_ms(budget), started_ms(clock()), waits(0) {}

  void begin_frame() {}
  bool allow_wait() {
    if (this->waits >= kIsodepWtxRunawayWaits) {
      return false;
    }
    ++this->waits;
    // Unsigned subtraction, so a clock that wraps mid command still measures
    // the elapsed time correctly.
    return static_cast<uint32_t>(this->now() - this->started_ms) < this->budget_ms;
  }
};

/// Send one frame and absorb any run of S(WTX) requests, returning the first
/// frame that is not a wait. Returns false if the PICC asks for more time than
/// `wtx` allows, or it deselects, or error recovery runs out.
///
/// Error recovery, ISO 14443-4 section 7.5.5. A frame that arrives damaged, or
/// does not arrive, is not the end of the exchange:
///  * rule 4: the reader sends R(NAK) carrying its current block number. A
///    card that did receive our block repeats its last block (the answer, or
///    its S(WTX) request). A card that never received it answers R(ACK) with
///    the other block number, and rule 6 has us send the block again.
///  * rule 5: while the card is chaining its answer to us the recovery frame
///    is R(ACK), which is the frame we sent anyway, so it is sent again.
/// At most kIsodepMaxRecoveries recovery frames go out per call. A silent card
/// (tx returns false with raw_len 0) gets kIsodepMaxSilentRecoveries of them,
/// so a card that has left the field is not waited for many times over.
template <typename Tx, typename Wtx>
inline bool isodep_send_and_settle(const uint8_t *frame, uint8_t frame_len,
                                   uint8_t *raw, uint8_t &raw_len,
                                   IsodepFrameKind &kind, Tx &tx, Wtx &wtx) {
  // Two bytes is the largest frame this ever rewrites in place (an S(WTX)
  // grant), but it starts as a copy of whatever the caller built.
  uint8_t out[kIsodepMaxFrame];
  uint8_t out_len = frame_len;
  std::memcpy(out, frame, frame_len);

  const uint8_t block_number = static_cast<uint8_t>(frame[0] & 0x01);
  const bool frame_is_r_ack = (frame[0] & 0xF6) == kPcbRAckBase;
  const bool frame_is_chained_i = (frame[0] & 0xC0) == 0x00 && (frame[0] & kPcbChaining) != 0;
  uint8_t recoveries = 0;
  uint8_t silent_recoveries = 0;

  wtx.begin_frame();
  while (true) {
    raw_len = 0;
    const bool arrived = tx(out, out_len, raw, raw_len);
    kind = arrived ? isodep_classify(raw, raw_len) : IsodepFrameKind::Unusable;

    if (arrived && kind == IsodepFrameKind::Deselect) {
      return false;
    }

    if (!arrived || kind == IsodepFrameKind::Unusable) {
      const bool silent = !arrived && raw_len == 0;
      if (recoveries >= kIsodepMaxRecoveries ||
          (silent && silent_recoveries >= kIsodepMaxSilentRecoveries)) {
        return false;
      }
      ++recoveries;
      if (silent) {
        ++silent_recoveries;
      }
      out[0] = static_cast<uint8_t>((frame_is_r_ack ? kPcbRAckBase : kPcbRNakBase) | block_number);
      out_len = 1;
      continue;
    }

    if (kind == IsodepFrameKind::SWtxRequest) {
      if (!wtx.allow_wait()) {
        return false;
      }
      // Grant the wait by echoing WTXM back in an S(WTX) response.
      out[0] = kPcbSWtxResponse;
      out[1] = raw[1];
      out_len = 2;
      continue;
    }

    if (kind == IsodepFrameKind::RAck && recoveries > 0 && !frame_is_r_ack) {
      // Answer to our R(NAK). The same block number as ours acknowledges a
      // chained block the card did receive (only its R(ACK) was lost). The
      // other block number means our block never arrived: send it again.
      const bool same_number = (raw[0] & 0x01) == block_number;
      if (same_number && frame_is_chained_i) {
        return true;
      }
      if (same_number) {
        return false;  // An R(ACK) cannot answer an unchained I-Block.
      }
      std::memcpy(out, frame, frame_len);
      out_len = frame_len;
      continue;
    }

    return true;
  }
}

/// Full APDU exchange with chaining in both directions.
///
/// On success `resp` holds the assembled response INF with every PCB stripped,
/// and `resp_len` its length. `block_number_io` is left where the next exchange
/// should pick it up.
template <typename Tx, typename Wtx>
inline bool isodep_exchange_apdu_frames_(const uint8_t *apdu, size_t apdu_len,
                                         uint8_t *resp, size_t resp_capacity, size_t &resp_len,
                                         uint8_t &block_number_io, uint16_t fsc, Tx &tx, Wtx &wtx) {
  resp_len = 0;
  if (apdu == nullptr || apdu_len == 0 || resp == nullptr) {
    return false;
  }

  const size_t max_payload = isodep_max_payload(fsc);
  uint8_t frame[kIsodepMaxFrame];
  uint8_t raw[kIsodepMaxFrame];
  uint8_t raw_len = 0;
  IsodepFrameKind kind = IsodepFrameKind::Unusable;

  // ── Send phase. Every fragment but the last carries the chaining bit and is
  // acknowledged with an R(ACK); the last one is answered with the response.
  size_t sent = 0;
  while (true) {
    const size_t remaining = apdu_len - sent;
    const size_t chunk = remaining > max_payload ? max_payload : remaining;
    const bool more = (chunk < remaining);

    frame[0] = static_cast<uint8_t>(kPcbIBlockBase | (block_number_io & 0x01) |
                                    (more ? kPcbChaining : 0));
    std::memcpy(frame + 1, apdu + sent, chunk);

    if (!isodep_send_and_settle(frame, static_cast<uint8_t>(chunk + 1), raw, raw_len, kind, tx, wtx)) {
      return false;
    }
    sent += chunk;

    if (!more) {
      break;  // raw now holds the first frame of the response.
    }

    // Mid-chain the PICC must acknowledge and nothing else.
    if (kind != IsodepFrameKind::RAck) {
      return false;
    }
    block_number_io ^= 1;
  }

  // ── Receive phase. `raw` already holds the first response frame.
  for (uint16_t block = 0; block < kIsodepMaxBlocks; ++block) {
    if (kind != IsodepFrameKind::IBlock && kind != IsodepFrameKind::IBlockChaining) {
      return false;
    }
    if (raw_len < 1) {
      return false;
    }

    const size_t payload = static_cast<size_t>(raw_len - 1);
    if (resp_len + payload > resp_capacity) {
      return false;  // Refuse to truncate an APDU response.
    }
    std::memcpy(resp + resp_len, raw + 1, payload);
    resp_len += payload;

    block_number_io ^= 1;

    if (kind == IsodepFrameKind::IBlock) {
      // A complete single-frame response still has to be long enough to carry
      // a status word. Chained fragments are allowed to be shorter than that.
      return resp_len >= 2;
    }

    // More to come: acknowledge with R(ACK) at the freshly toggled number.
    frame[0] = static_cast<uint8_t>(kPcbRAckBase | (block_number_io & 0x01));
    if (!isodep_send_and_settle(frame, 1, raw, raw_len, kind, tx, wtx)) {
      return false;
    }
  }
  return false;  // PICC chained without end.
}

/// Full APDU exchange for a reader: S(WTX) waiting is bounded by a time budget
/// for the whole command (see kIsodepWtxBudgetMs). `now` is a callable
/// returning a millisecond count as uint32_t, taken by reference like `tx`.
///
/// On failure `resp_len` is 0, so a caller that ignores the return value does
/// not read a partly assembled response as if it were whole.
template <typename Tx, typename Now>
inline bool isodep_exchange_apdu(const uint8_t *apdu, size_t apdu_len,
                                 uint8_t *resp, size_t resp_capacity, size_t &resp_len,
                                 uint8_t &block_number_io, uint16_t fsc, Tx &tx, Now &now,
                                 uint32_t wtx_budget_ms = kIsodepWtxBudgetMs) {
  IsodepWtxTimeBudget<Now> wtx(now, wtx_budget_ms);
  const bool ok = isodep_exchange_apdu_frames_(apdu, apdu_len, resp, resp_capacity, resp_len,
                                               block_number_io, fsc, tx, wtx);
  if (!ok) {
    resp_len = 0;
  }
  return ok;
}

/// The same exchange with no clock: S(WTX) waiting is bounded by a count per
/// frame (kIsodepMaxWtxWaits). For host tests; a reader passes a clock.
template <typename Tx>
inline bool isodep_exchange_apdu(const uint8_t *apdu, size_t apdu_len,
                                 uint8_t *resp, size_t resp_capacity, size_t &resp_len,
                                 uint8_t &block_number_io, uint16_t fsc, Tx &tx) {
  IsodepWtxCountLimit wtx;
  const bool ok = isodep_exchange_apdu_frames_(apdu, apdu_len, resp, resp_capacity, resp_len,
                                               block_number_io, fsc, tx, wtx);
  if (!ok) {
    resp_len = 0;
  }
  return ok;
}

}  // namespace st25r
}  // namespace esphome
