/*
 * Unit tests for isodep_apdu.h and the isodep_wtx.h wrapper.
 *
 * These cover the ISO 14443-4 block chaining that long APDUs need and the driver
 * did not previously have: a command split across several I-Blocks with
 * R(ACK)s between them, a response split the same way, S(WTX) waits arriving
 * at any point, and the failure modes we deliberately do not paper over.
 *
 * The transceive callable is scripted, so none of this needs a bus, a chip or
 * a tag. Frames the code under test sends are recorded and asserted on, which
 * matters more than the payload here: getting a PCB or a block number wrong is
 * exactly the kind of bug that shows up as an intermittent failed tap months
 * later.
 *
 * Compile & run:
 *   make -C tests/unit run
 * or directly:
 *   g++ -std=c++11 -I../../components/st25r test_isodep.cpp -o test_isodep && ./test_isodep
 */

#include "isodep_wtx.h"
#include "isodep_apdu.h"

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace esphome::st25r;

// ── Minimal test framework, same shape as test_crypto1.cpp ───────────────────

static int g_pass = 0;
static int g_fail = 0;
static const char *g_test_name = "";

#define BEGIN_TEST(name)  do { g_test_name = (name); } while(0)
#define END_TEST()        do { printf("  PASS: %s\n", g_test_name); g_pass++; } while(0)

#define ASSERT_EQ(actual, expected)                                          \
  do {                                                                       \
    long long a_ = (long long)(actual), e_ = (long long)(expected);          \
    if (a_ != e_) {                                                          \
      printf("  FAIL: %s\n    %s:%d: %s == %lld, expected %lld\n",           \
             g_test_name, __FILE__, __LINE__, #actual, a_, e_);              \
      g_fail++;                                                              \
      return;                                                                \
    }                                                                        \
  } while(0)

#define ASSERT_TRUE(cond)                                                    \
  do {                                                                       \
    if (!(cond)) {                                                           \
      printf("  FAIL: %s\n    %s:%d: expected true: %s\n",                   \
             g_test_name, __FILE__, __LINE__, #cond);                        \
      g_fail++;                                                              \
      return;                                                                \
    }                                                                        \
  } while(0)

#define ASSERT_FALSE(cond) ASSERT_TRUE(!(cond))

#define ASSERT_BYTES(actual, actual_len, expected, expected_len)             \
  do {                                                                       \
    ASSERT_EQ((actual_len), (expected_len));                                 \
    if (std::memcmp((actual), (expected), (expected_len)) != 0) {            \
      printf("  FAIL: %s\n    %s:%d: byte mismatch in %s\n",                 \
             g_test_name, __FILE__, __LINE__, #actual);                      \
      g_fail++;                                                              \
      return;                                                                \
    }                                                                        \
  } while(0)

// ── Scripted PICC ────────────────────────────────────────────────────────────

using Frame = std::vector<uint8_t>;

/// A response equal to this makes the transceive report a damaged frame.
static const std::vector<uint8_t> kDamaged = {0xDE, 0xAD, 0xBE, 0xEF, 0x00};

/// Replays a fixed list of responses and records every frame it was given.
/// A response of length 0 makes the transceive itself fail, which models a
/// timeout rather than a protocol error.
struct ScriptedPicc {
  std::vector<Frame> responses;
  std::vector<Frame> sent;
  size_t index = 0;

  bool operator()(const uint8_t *frame, uint8_t frame_len,
                  uint8_t *raw_resp, uint8_t &raw_len) {
    sent.emplace_back(frame, frame + frame_len);
    if (index >= responses.size()) {
      raw_len = 0;
      return false;
    }
    const Frame &r = responses[index++];
    if (r.empty()) {
      raw_len = 0;
      return false;
    }
    if (r == kDamaged) {
      raw_len = 1;  // something arrived, and it was not a good frame
      return false;
    }
    std::memcpy(raw_resp, r.data(), r.size());
    raw_len = static_cast<uint8_t>(r.size());
    return true;
  }
};

/// A clock the tests drive by hand. Every transceive costs `step_ms`, which is
/// how a card that keeps the reader waiting shows up on the reader's side.
struct FakeClock {
  uint32_t now_ms = 0;
  uint32_t operator()() const { return now_ms; }
};

/// ScriptedPicc, with every frame it answers taking `step_ms` on the clock.
struct TimedPicc {
  ScriptedPicc picc;
  FakeClock *clock = nullptr;
  uint32_t step_ms = 0;

  bool operator()(const uint8_t *frame, uint8_t frame_len,
                  uint8_t *raw_resp, uint8_t &raw_len) {
    clock->now_ms += step_ms;
    return picc(frame, frame_len, raw_resp, raw_len);
  }
};

/// Build an I-Block: payload prefixed with a PCB.
static Frame iblock(uint8_t block_num, bool chaining, const std::vector<uint8_t> &payload) {
  Frame f;
  f.push_back(static_cast<uint8_t>(0x02 | (block_num & 1) | (chaining ? 0x10 : 0x00)));
  f.insert(f.end(), payload.begin(), payload.end());
  return f;
}

static Frame rack(uint8_t block_num) {
  return Frame{static_cast<uint8_t>(0xA2 | (block_num & 1))};
}

static Frame swtx(uint8_t wtxm) {
  return Frame{0xF2, wtxm};
}

/// A predictable filler so reassembly errors show up as wrong values, not
/// merely wrong lengths.
static std::vector<uint8_t> ramp(size_t n, uint8_t start = 0) {
  std::vector<uint8_t> v(n);
  for (size_t i = 0; i < n; ++i) {
    v[i] = static_cast<uint8_t>(start + i);
  }
  return v;
}

// ── FSC helpers ──────────────────────────────────────────────────────────────

static void test_fsc_table() {
  BEGIN_TEST("FSC lookup covers the ISO 14443-4 table and clamps RFU values");
  ASSERT_EQ(isodep_fsc_from_fsci(0), 16);
  ASSERT_EQ(isodep_fsc_from_fsci(2), 32);
  ASSERT_EQ(isodep_fsc_from_fsci(5), 64);
  ASSERT_EQ(isodep_fsc_from_fsci(7), 128);
  ASSERT_EQ(isodep_fsc_from_fsci(8), 256);
  // 9-15 are RFU. Clamping up is the safe direction: we would rather send a
  // frame the PICC can hold than refuse to talk to it.
  ASSERT_EQ(isodep_fsc_from_fsci(9), 256);
  ASSERT_EQ(isodep_fsc_from_fsci(15), 256);
  END_TEST();
}

static void test_ats_parsing() {
  BEGIN_TEST("ATS FSC parsing, including the legal short-ATS default");
  const uint8_t ats_128[] = {0x05, 0x77, 0x80, 0x02, 0x00};  // T0 low nibble 7
  ASSERT_EQ(isodep_parse_ats_fsc(ats_128, sizeof(ats_128)), 128);

  const uint8_t ats_32[] = {0x02, 0x02};
  ASSERT_EQ(isodep_parse_ats_fsc(ats_32, sizeof(ats_32)), 32);

  // TL only, or nothing at all: ISO says assume the minimum.
  const uint8_t ats_short[] = {0x01};
  ASSERT_EQ(isodep_parse_ats_fsc(ats_short, sizeof(ats_short)), 32);
  ASSERT_EQ(isodep_parse_ats_fsc(nullptr, 0), 32);
  END_TEST();
}

static void test_max_payload() {
  BEGIN_TEST("Max payload deducts PCB and CRC, and never exceeds one frame");
  ASSERT_EQ(isodep_max_payload(32), 29);
  ASSERT_EQ(isodep_max_payload(128), 125);
  // FSC 256 would allow 253, which fits. The clamp exists for the degenerate
  // cases below it, not for this one.
  ASSERT_EQ(isodep_max_payload(256), 253);
  ASSERT_EQ(isodep_max_payload(3), 1);
  ASSERT_EQ(isodep_max_payload(0), 1);
  END_TEST();
}

// ── Single frame ─────────────────────────────────────────────────────────────

static void test_single_frame_exchange() {
  BEGIN_TEST("Single frame out, single frame back, block number toggles once");
  ScriptedPicc picc;
  picc.responses = {iblock(0, false, {0x6F, 0x00, 0x90, 0x00})};

  const uint8_t apdu[] = {0x00, 0xA4, 0x04, 0x00};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 128, picc));

  const uint8_t expect[] = {0x6F, 0x00, 0x90, 0x00};
  ASSERT_BYTES(resp, resp_len, expect, sizeof(expect));
  ASSERT_EQ(block, 1);

  ASSERT_EQ(picc.sent.size(), 1);
  ASSERT_EQ(picc.sent[0][0], 0x02);  // I-Block, block 0, no chaining
  ASSERT_EQ(picc.sent[0].size(), sizeof(apdu) + 1);
  END_TEST();
}

static void test_block_number_alternates_across_calls() {
  BEGIN_TEST("Block number alternates across consecutive exchanges");
  ScriptedPicc picc;
  picc.responses = {iblock(0, false, {0x90, 0x00}), iblock(1, false, {0x90, 0x00})};

  const uint8_t apdu[] = {0x00, 0xB0, 0x00, 0x00};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 128, picc));
  ASSERT_EQ(block, 1);
  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 128, picc));
  ASSERT_EQ(block, 0);

  ASSERT_EQ(picc.sent[0][0], 0x02);
  ASSERT_EQ(picc.sent[1][0], 0x03);
  END_TEST();
}

static void test_response_needs_status_word() {
  BEGIN_TEST("An unchained response shorter than a status word is rejected");
  ScriptedPicc picc;
  picc.responses = {iblock(0, false, {0x90})};

  const uint8_t apdu[] = {0x00, 0xB0};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_FALSE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                    resp_len, block, 128, picc));
  END_TEST();
}

// ── S(WTX) ───────────────────────────────────────────────────────────────────

static void test_wtx_is_granted_and_echoed() {
  BEGIN_TEST("S(WTX) is granted with the WTXM echoed back, then the exchange continues");
  ScriptedPicc picc;
  picc.responses = {swtx(0x05), swtx(0x0A), iblock(0, false, {0x90, 0x00})};

  const uint8_t apdu[] = {0x80, 0xAA};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 128, picc));
  ASSERT_EQ(resp_len, 2);

  // Frame 0 is the command; 1 and 2 are the WTX grants carrying WTXM back.
  ASSERT_EQ(picc.sent.size(), 3);
  ASSERT_EQ(picc.sent[1][0], 0xF2);
  ASSERT_EQ(picc.sent[1][1], 0x05);
  ASSERT_EQ(picc.sent[2][0], 0xF2);
  ASSERT_EQ(picc.sent[2][1], 0x0A);
  // The block number moves once for the exchange, not once per wait.
  ASSERT_EQ(block, 1);
  END_TEST();
}

static void test_endless_wtx_gives_up() {
  BEGIN_TEST("A PICC that only ever asks for more time is eventually abandoned");
  ScriptedPicc picc;
  for (int i = 0; i < 200; ++i) {
    picc.responses.push_back(swtx(0x01));
  }

  const uint8_t apdu[] = {0x80, 0xAA};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_FALSE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                    resp_len, block, 128, picc));
  ASSERT_TRUE(picc.sent.size() <= kIsodepMaxWtxWaits + 2);
  END_TEST();
}

static void test_wtx_limit_is_40() {
  BEGIN_TEST("With no clock, the S(WTX) limit is 40 waits in a row");
  // A card doing public key work was seen asking for 14 waits in one
  // exchange; the old limit of 8 abandoned it.
  ASSERT_EQ(kIsodepMaxWtxWaits, 40);
  ASSERT_EQ(kIsodepMaxWtx, kIsodepMaxWtxWaits);
  END_TEST();
}

static void test_wtx_up_to_limit_succeeds() {
  BEGIN_TEST("Exactly kIsodepMaxWtxWaits waits are granted and the answer is taken");
  ScriptedPicc picc;
  for (int i = 0; i < kIsodepMaxWtxWaits; ++i) {
    picc.responses.push_back(swtx(0x01));
  }
  picc.responses.push_back(iblock(0, false, {0x90, 0x00}));

  const uint8_t apdu[] = {0x80, 0xAA};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 64, picc));
  ASSERT_EQ(resp_len, 2);
  // The command, then one S(WTX) grant per wait.
  ASSERT_EQ(picc.sent.size(), kIsodepMaxWtxWaits + 1);
  ASSERT_EQ(block, 1);
  END_TEST();
}

static void test_wtx_one_past_limit_fails() {
  BEGIN_TEST("One wait past kIsodepMaxWtxWaits abandons the exchange");
  ScriptedPicc picc;
  for (int i = 0; i < kIsodepMaxWtxWaits + 1; ++i) {
    picc.responses.push_back(swtx(0x01));
  }
  picc.responses.push_back(iblock(0, false, {0x90, 0x00}));

  const uint8_t apdu[] = {0x80, 0xAA};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_FALSE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                    resp_len, block, 64, picc));
  // The extra wait is not granted, and the block number is not moved.
  ASSERT_EQ(picc.sent.size(), kIsodepMaxWtxWaits + 1);
  ASSERT_EQ(block, 0);
  END_TEST();
}

static void test_wtx_limit_applies_per_frame() {
  BEGIN_TEST("The S(WTX) limit counts per frame, not per chained exchange");
  // 30 waits before the R(ACK) of a chained command and 30 more before the
  // answer: 60 in the exchange, never more than 40 in a row.
  ScriptedPicc picc;
  for (int i = 0; i < 30; ++i) picc.responses.push_back(swtx(0x01));
  picc.responses.push_back(rack(0));
  for (int i = 0; i < 30; ++i) picc.responses.push_back(swtx(0x01));
  picc.responses.push_back(iblock(1, false, {0x90, 0x00}));

  std::vector<uint8_t> apdu = ramp(100);
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_TRUE(isodep_exchange_apdu(apdu.data(), apdu.size(), resp, sizeof(resp),
                                   resp_len, block, 64, picc));
  ASSERT_EQ(resp_len, 2);
  END_TEST();
}

// ── S(WTX) against a time budget ─────────────────────────────────────────────
//
// With a clock, waiting is bounded by time per command and not by a count. A
// weak field or a small antenna makes a card ask more often for the same work,
// so a count that suits one coupling cuts off another.

static void test_wtx_budget_allows_many_short_waits() {
  BEGIN_TEST("Time budget: 100 waits of 40 ms are granted, well past the count limit");
  FakeClock clock;
  TimedPicc picc;
  picc.clock = &clock;
  picc.step_ms = 40;
  for (int i = 0; i < 100; ++i) picc.picc.responses.push_back(swtx(0x01));
  picc.picc.responses.push_back(iblock(0, false, {0x90, 0x00}));

  const uint8_t apdu[] = {0x80, 0xAA};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 64, picc, clock));
  ASSERT_EQ(resp_len, 2);
  ASSERT_EQ(picc.picc.sent.size(), 101);
  ASSERT_EQ(block, 1);
  END_TEST();
}

static void test_wtx_budget_expires() {
  BEGIN_TEST("Time budget: a card still asking after the budget is abandoned");
  FakeClock clock;
  TimedPicc picc;
  picc.clock = &clock;
  picc.step_ms = 100;
  for (int i = 0; i < 200; ++i) picc.picc.responses.push_back(swtx(0x01));
  picc.picc.responses.push_back(iblock(0, false, {0x90, 0x00}));

  const uint8_t apdu[] = {0x80, 0xAA};
  uint8_t resp[64];
  size_t resp_len = 99;
  uint8_t block = 0;

  ASSERT_FALSE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                    resp_len, block, 64, picc, clock, 1000));
  // Requests seen at 100, 200 .. 900 ms are granted; the one at 1000 is not.
  // That is the command plus nine grants.
  ASSERT_EQ(picc.picc.sent.size(), 10);
  ASSERT_EQ(resp_len, 0);
  ASSERT_EQ(block, 0);
  END_TEST();
}

static void test_wtx_budget_default_is_five_seconds() {
  BEGIN_TEST("Time budget: the default is 5 s per command");
  ASSERT_EQ(kIsodepWtxBudgetMs, 5000);

  FakeClock clock;
  TimedPicc picc;
  picc.clock = &clock;
  picc.step_ms = 50;
  // 99 waits end at 4950 ms, inside the budget. The 100th request arrives at
  // 5000 ms and is refused.
  for (int i = 0; i < 99; ++i) picc.picc.responses.push_back(swtx(0x01));
  picc.picc.responses.push_back(iblock(0, false, {0x90, 0x00}));

  const uint8_t apdu[] = {0x80, 0xAA};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;
  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 64, picc, clock));

  FakeClock clock2;
  TimedPicc picc2;
  picc2.clock = &clock2;
  picc2.step_ms = 50;
  for (int i = 0; i < 100; ++i) picc2.picc.responses.push_back(swtx(0x01));
  picc2.picc.responses.push_back(iblock(0, false, {0x90, 0x00}));
  block = 0;
  ASSERT_FALSE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                    resp_len, block, 64, picc2, clock2));
  END_TEST();
}

static void test_wtx_budget_is_per_command() {
  BEGIN_TEST("Time budget: it covers the whole command, across chained frames");
  // 600 ms of waiting before the R(ACK) of a chained command and 600 ms more
  // before the answer. Either run fits a 1 s budget alone; together they do not.
  FakeClock clock;
  TimedPicc picc;
  picc.clock = &clock;
  picc.step_ms = 100;
  for (int i = 0; i < 5; ++i) picc.picc.responses.push_back(swtx(0x01));
  picc.picc.responses.push_back(rack(0));
  for (int i = 0; i < 5; ++i) picc.picc.responses.push_back(swtx(0x01));
  picc.picc.responses.push_back(iblock(1, false, {0x90, 0x00}));

  std::vector<uint8_t> apdu = ramp(100);
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_FALSE(isodep_exchange_apdu(apdu.data(), apdu.size(), resp, sizeof(resp),
                                    resp_len, block, 64, picc, clock, 1000));

  // A fresh command starts a fresh budget: the same card passes at 2 s.
  FakeClock clock2;
  TimedPicc picc2;
  picc2.clock = &clock2;
  picc2.step_ms = 100;
  picc2.picc.responses = picc.picc.responses;
  block = 0;
  ASSERT_TRUE(isodep_exchange_apdu(apdu.data(), apdu.size(), resp, sizeof(resp),
                                   resp_len, block, 64, picc2, clock2, 2000));
  ASSERT_EQ(resp_len, 2);
  END_TEST();
}

static void test_wtx_budget_survives_clock_wrap() {
  BEGIN_TEST("Time budget: a millisecond clock wrapping mid command does not end it early or late");
  FakeClock clock;
  clock.now_ms = 0xFFFFFF00u;  // 256 ms before the wrap
  TimedPicc picc;
  picc.clock = &clock;
  picc.step_ms = 100;
  for (int i = 0; i < 8; ++i) picc.picc.responses.push_back(swtx(0x01));
  picc.picc.responses.push_back(iblock(0, false, {0x90, 0x00}));

  const uint8_t apdu[] = {0x80, 0xAA};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;
  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 64, picc, clock, 1000));

  FakeClock clock2;
  clock2.now_ms = 0xFFFFFF00u;
  TimedPicc picc2;
  picc2.clock = &clock2;
  picc2.step_ms = 100;
  for (int i = 0; i < 20; ++i) picc2.picc.responses.push_back(swtx(0x01));
  picc2.picc.responses.push_back(iblock(0, false, {0x90, 0x00}));
  block = 0;
  ASSERT_FALSE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                    resp_len, block, 64, picc2, clock2, 1000));
  ASSERT_EQ(picc2.picc.sent.size(), 10);
  END_TEST();
}

static void test_wtx_budget_stuck_clock_still_terminates() {
  BEGIN_TEST("Time budget: a clock that never advances cannot make the wait endless");
  FakeClock clock;
  TimedPicc picc;
  picc.clock = &clock;
  picc.step_ms = 0;
  for (int i = 0; i < 10000; ++i) picc.picc.responses.push_back(swtx(0x01));

  const uint8_t apdu[] = {0x80, 0xAA};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;
  ASSERT_FALSE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                    resp_len, block, 64, picc, clock));
  ASSERT_EQ(picc.picc.sent.size(), static_cast<size_t>(kIsodepWtxRunawayWaits) + 1);
  END_TEST();
}

static void test_wtx_budget_no_waits_ignores_clock() {
  BEGIN_TEST("Time budget: a slow answer with no S(WTX) is not cut off by the budget");
  // The budget bounds waiting the card asks for. A single slow frame is the
  // frame timeout's business, below this layer.
  FakeClock clock;
  TimedPicc picc;
  picc.clock = &clock;
  picc.step_ms = 9000;
  picc.picc.responses = {iblock(0, false, {0x90, 0x00})};

  const uint8_t apdu[] = {0x80, 0xAA};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;
  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 64, picc, clock));
  ASSERT_EQ(resp_len, 2);
  END_TEST();
}

static void test_wtx_during_receive_chain() {
  BEGIN_TEST("S(WTX) arriving midway through a chained response is handled");
  ScriptedPicc picc;
  picc.responses = {
      iblock(0, true, ramp(4, 0x10)),
      swtx(0x03),
      iblock(1, false, ramp(4, 0x20)),
  };

  const uint8_t apdu[] = {0x80, 0xBB};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 128, picc));
  ASSERT_EQ(resp_len, 8);
  ASSERT_EQ(resp[0], 0x10);
  ASSERT_EQ(resp[4], 0x20);
  END_TEST();
}

// ── Chaining, send direction ─────────────────────────────────────────────────

static void test_send_chaining() {
  BEGIN_TEST("A long command splits into chained I-Blocks acknowledged by R(ACK)");
  // FSC 32 gives 29 payload bytes per frame. 70 bytes is three frames: 29, 29, 12.
  ScriptedPicc picc;
  picc.responses = {rack(0), rack(1), iblock(0, false, {0x90, 0x00})};

  std::vector<uint8_t> apdu = ramp(70);
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_TRUE(isodep_exchange_apdu(apdu.data(), apdu.size(), resp, sizeof(resp),
                                   resp_len, block, 32, picc));
  ASSERT_EQ(resp_len, 2);
  ASSERT_EQ(picc.sent.size(), 3);

  // First two carry the chaining bit and alternate block numbers 0 then 1;
  // the last drops chaining. That final block number is 0 again.
  ASSERT_EQ(picc.sent[0][0], 0x12);
  ASSERT_EQ(picc.sent[1][0], 0x13);
  ASSERT_EQ(picc.sent[2][0], 0x02);
  ASSERT_EQ(picc.sent[0].size(), 30);
  ASSERT_EQ(picc.sent[1].size(), 30);
  ASSERT_EQ(picc.sent[2].size(), 13);

  // Reassemble what the PICC actually received and check nothing was dropped
  // or duplicated at a fragment boundary.
  std::vector<uint8_t> got;
  for (const Frame &f : picc.sent) {
    got.insert(got.end(), f.begin() + 1, f.end());
  }
  ASSERT_BYTES(got.data(), got.size(), apdu.data(), apdu.size());
  END_TEST();
}

static void test_send_chaining_exact_multiple() {
  BEGIN_TEST("A command that is an exact multiple of the frame size does not send an empty tail");
  // FSC 32, payload 29. 58 bytes is exactly two frames.
  ScriptedPicc picc;
  picc.responses = {rack(0), iblock(0, false, {0x90, 0x00})};

  std::vector<uint8_t> apdu = ramp(58);
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_TRUE(isodep_exchange_apdu(apdu.data(), apdu.size(), resp, sizeof(resp),
                                   resp_len, block, 32, picc));
  ASSERT_EQ(picc.sent.size(), 2);
  ASSERT_EQ(picc.sent[0][0], 0x12);  // chained
  ASSERT_EQ(picc.sent[1][0], 0x03);  // final, block 1, no chaining
  END_TEST();
}

static void test_send_chaining_requires_ack() {
  BEGIN_TEST("An I-Block where an R(ACK) was due aborts the exchange");
  ScriptedPicc picc;
  picc.responses = {iblock(0, false, {0x90, 0x00})};

  std::vector<uint8_t> apdu = ramp(70);
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_FALSE(isodep_exchange_apdu(apdu.data(), apdu.size(), resp, sizeof(resp),
                                    resp_len, block, 32, picc));
  END_TEST();
}

// ── Chaining, receive direction ──────────────────────────────────────────────

static void test_receive_chaining() {
  BEGIN_TEST("A chained response is reassembled and each fragment acknowledged");
  ScriptedPicc picc;
  picc.responses = {
      iblock(0, true, ramp(20, 0x00)),
      iblock(1, true, ramp(20, 0x20)),
      iblock(0, false, ramp(6, 0x40)),
  };

  const uint8_t apdu[] = {0x80, 0xCA, 0x00, 0x00};
  uint8_t resp[128];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 128, picc));
  ASSERT_EQ(resp_len, 46);
  ASSERT_EQ(resp[0], 0x00);
  ASSERT_EQ(resp[20], 0x20);
  ASSERT_EQ(resp[40], 0x40);

  // One command frame then two R(ACK)s at the toggled block numbers.
  ASSERT_EQ(picc.sent.size(), 3);
  ASSERT_EQ(picc.sent[0][0], 0x02);
  ASSERT_EQ(picc.sent[1].size(), 1);
  ASSERT_EQ(picc.sent[1][0], 0xA3);
  ASSERT_EQ(picc.sent[2].size(), 1);
  ASSERT_EQ(picc.sent[2][0], 0xA2);
  END_TEST();
}

static void test_receive_chaining_respects_capacity() {
  BEGIN_TEST("A response larger than the buffer fails rather than truncating");
  ScriptedPicc picc;
  picc.responses = {
      iblock(0, true, ramp(30)),
      iblock(1, true, ramp(30)),
      iblock(0, false, ramp(30)),
  };

  const uint8_t apdu[] = {0x80, 0xCA};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_FALSE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                    resp_len, block, 128, picc));
  // The two fragments that did fit are not reported as a response.
  ASSERT_EQ(resp_len, 0);
  END_TEST();
}

static void test_both_directions_chain() {
  BEGIN_TEST("A long command and a long response chain in the same exchange");
  ScriptedPicc picc;
  picc.responses = {
      rack(0),
      iblock(1, true, ramp(29, 0x50)),
      iblock(0, false, ramp(10, 0x70)),
  };

  std::vector<uint8_t> apdu = ramp(50, 0x80);
  uint8_t resp[128];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_TRUE(isodep_exchange_apdu(apdu.data(), apdu.size(), resp, sizeof(resp),
                                   resp_len, block, 32, picc));
  ASSERT_EQ(resp_len, 39);
  ASSERT_EQ(resp[0], 0x50);
  ASSERT_EQ(resp[29], 0x70);
  END_TEST();
}

// ── Failure modes we choose not to paper over ────────────────────────────────

static void test_deselect_is_terminal() {
  BEGIN_TEST("S(DESELECT) ends the exchange rather than being answered");
  ScriptedPicc picc;
  picc.responses = {Frame{0xC2}};

  const uint8_t apdu[] = {0x00, 0xA4};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_FALSE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                    resp_len, block, 128, picc));
  ASSERT_EQ(picc.sent.size(), 1);
  END_TEST();
}

static void test_damaged_answer_is_asked_for_again() {
  BEGIN_TEST("A damaged answer gets R(NAK) and the card's repeat is used");
  ScriptedPicc picc;
  picc.responses = {kDamaged, iblock(0, false, {0x6F, 0x00, 0x90, 0x00})};
  const uint8_t apdu[] = {0x00, 0xA4};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;
  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 128, picc));
  ASSERT_EQ(resp_len, 4);
  ASSERT_EQ(picc.sent.size(), 2);
  ASSERT_EQ(picc.sent[1].size(), 1);
  ASSERT_EQ(picc.sent[1][0], 0xB2);
  ASSERT_EQ(block, 1);
  END_TEST();
}

static void test_one_silence_is_recovered_two_are_not() {
  BEGIN_TEST("Silence gets one R(NAK); a second silence ends the exchange");
  const uint8_t apdu[] = {0x00, 0xA4};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 1;
  ScriptedPicc picc;
  picc.responses = {Frame{}, iblock(1, false, {0x90, 0x00})};
  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 128, picc));
  ASSERT_EQ(picc.sent.size(), 2);
  ASSERT_EQ(picc.sent[1][0], 0xB3);

  ScriptedPicc gone;
  gone.responses = {Frame{}, Frame{}, iblock(0, false, {0x90, 0x00})};
  block = 0;
  ASSERT_FALSE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                    resp_len, block, 128, gone));
  ASSERT_EQ(gone.sent.size(), 2);
  ASSERT_EQ(resp_len, 0);
  END_TEST();
}

static void test_recovery_gives_up() {
  BEGIN_TEST("Recovery stops after kIsodepMaxRecoveries frames");
  ScriptedPicc picc;
  picc.responses = {kDamaged, kDamaged, kDamaged, kDamaged, iblock(0, false, {0x90, 0x00})};
  const uint8_t apdu[] = {0x00, 0xA4};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;
  ASSERT_FALSE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                    resp_len, block, 128, picc));
  ASSERT_EQ(picc.sent.size(), static_cast<size_t>(1 + kIsodepMaxRecoveries));
  END_TEST();
}

static void test_block_the_card_never_got_is_sent_again() {
  BEGIN_TEST("R(ACK) with the other block number after R(NAK): our block is resent");
  ScriptedPicc picc;
  picc.responses = {kDamaged, rack(1), iblock(0, false, {0x90, 0x00})};
  const uint8_t apdu[] = {0x00, 0xA4, 0x04};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;
  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 128, picc));
  ASSERT_EQ(picc.sent.size(), 3);
  ASSERT_EQ(picc.sent[1][0], 0xB2);
  ASSERT_EQ(picc.sent[2].size(), picc.sent[0].size());
  ASSERT_TRUE(picc.sent[2] == picc.sent[0]);
  ASSERT_EQ(resp_len, 2);
  END_TEST();
}

static void test_damaged_frame_while_card_chains() {
  BEGIN_TEST("A damaged frame mid answer: R(ACK) is repeated, nothing is doubled");
  ScriptedPicc picc;
  picc.responses = {iblock(0, true, {0x01, 0x02, 0x03}), kDamaged, iblock(1, false, {0x04, 0x90, 0x00})};
  const uint8_t apdu[] = {0x00, 0xB0};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;
  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 128, picc));
  const uint8_t expected[] = {0x01, 0x02, 0x03, 0x04, 0x90, 0x00};
  ASSERT_EQ(resp_len, sizeof(expected));
  ASSERT_TRUE(std::memcmp(resp, expected, sizeof(expected)) == 0);
  ASSERT_EQ(picc.sent.size(), 3);
  ASSERT_EQ(picc.sent[1][0], 0xA3);
  ASSERT_EQ(picc.sent[2][0], 0xA3);
  END_TEST();
}

static void test_damaged_frame_during_wtx() {
  BEGIN_TEST("A damaged frame after an S(WTX) grant: R(NAK), the request repeats, the wait goes on");
  ScriptedPicc picc;
  picc.responses = {swtx(0x05), kDamaged, swtx(0x05), iblock(0, false, {0x90, 0x00})};
  const uint8_t apdu[] = {0x80, 0x80};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;
  ASSERT_TRUE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                   resp_len, block, 128, picc));
  ASSERT_EQ(picc.sent.size(), 4);
  ASSERT_EQ(picc.sent[1][0], 0xF2);
  ASSERT_EQ(picc.sent[2][0], 0xB2);
  ASSERT_EQ(picc.sent[3][0], 0xF2);
  END_TEST();
}

static void test_lost_ack_while_we_chain() {
  BEGIN_TEST("Our chained block: a lost R(ACK) is recovered without resending the block");
  ScriptedPicc picc;
  picc.responses = {kDamaged, rack(0), iblock(1, false, {0x90, 0x00})};
  std::vector<uint8_t> apdu(20, 0x55);
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;
  // FSC 16 leaves 13 bytes a frame, so 20 bytes go out as two blocks.
  ASSERT_TRUE(isodep_exchange_apdu(apdu.data(), apdu.size(), resp, sizeof(resp),
                                   resp_len, block, 16, picc));
  ASSERT_EQ(picc.sent.size(), 3);
  ASSERT_EQ(picc.sent[0][0], 0x12);
  ASSERT_EQ(picc.sent[1][0], 0xB2);
  ASSERT_EQ(picc.sent[2][0], 0x03);
  ASSERT_EQ(picc.sent[2].size(), 8);
  END_TEST();
}

static void test_card_sending_nak_ends_the_exchange() {
  BEGIN_TEST("A card that only ever answers R(NAK) ends the exchange after the recovery limit");
  ScriptedPicc picc;
  picc.responses = {Frame{0xB2}};

  const uint8_t apdu[] = {0x00, 0xA4};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_FALSE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                    resp_len, block, 128, picc));
  END_TEST();
}

static void test_transceive_failure_propagates() {
  BEGIN_TEST("A timeout from the bus layer fails the exchange");
  ScriptedPicc picc;
  picc.responses = {Frame{}};

  const uint8_t apdu[] = {0x00, 0xA4};
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_FALSE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                    resp_len, block, 128, picc));
  END_TEST();
}

static void test_empty_apdu_rejected() {
  BEGIN_TEST("An empty APDU is rejected without touching the bus");
  ScriptedPicc picc;
  uint8_t resp[64];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_FALSE(isodep_exchange_apdu(nullptr, 0, resp, sizeof(resp),
                                    resp_len, block, 128, picc));
  ASSERT_EQ(picc.sent.size(), 0);
  END_TEST();
}

static void test_endless_picc_chaining_terminates() {
  BEGIN_TEST("A PICC that chains forever is abandoned rather than looping");
  ScriptedPicc picc;
  for (int i = 0; i < 400; ++i) {
    picc.responses.push_back(iblock(static_cast<uint8_t>(i & 1), true, {0x00}));
  }

  const uint8_t apdu[] = {0x00, 0xA4};
  static uint8_t resp[8192];
  size_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_FALSE(isodep_exchange_apdu(apdu, sizeof(apdu), resp, sizeof(resp),
                                    resp_len, block, 128, picc));
  END_TEST();
}

// ── The wrapper the rest of the driver still calls ───────────────────────────

static void test_wrapper_single_frame() {
  BEGIN_TEST("isodep_process_loop still behaves for the single-frame case");
  ScriptedPicc picc;
  picc.responses = {iblock(0, false, {0x03, 0x90, 0x00})};

  const uint8_t apdu[] = {0x00, 0xB0, 0x00, 0x00, 0x03};
  uint8_t resp[64];
  uint8_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_TRUE(isodep_process_loop(apdu, sizeof(apdu), resp, resp_len, block, picc));
  ASSERT_EQ(resp_len, 3);
  ASSERT_EQ(resp[0], 0x03);
  ASSERT_EQ(block, 1);
  END_TEST();
}

static void test_wrapper_bounds_response() {
  BEGIN_TEST("isodep_process_loop refuses a response past its 63-byte bound");
  ScriptedPicc picc;
  picc.responses = {
      iblock(0, true, ramp(40)),
      iblock(1, false, ramp(40)),
  };

  const uint8_t apdu[] = {0x00, 0xB0};
  uint8_t resp[64];
  uint8_t resp_len = 0xFF;
  uint8_t block = 0;

  ASSERT_FALSE(isodep_process_loop(apdu, sizeof(apdu), resp, resp_len, block, picc));
  // On failure the length is cleared, so a caller that ignores the return
  // value at least does not read stale bytes.
  ASSERT_EQ(resp_len, 0);
  END_TEST();
}

static void test_wrapper_now_chains_long_commands() {
  BEGIN_TEST("isodep_process_loop chains a long command instead of rejecting it");
  // The old implementation returned false for any APDU past 63 bytes.
  ScriptedPicc picc;
  picc.responses = {rack(0), iblock(0, false, {0x90, 0x00})};

  std::vector<uint8_t> apdu = ramp(100);
  uint8_t resp[64];
  uint8_t resp_len = 0;
  uint8_t block = 0;

  ASSERT_TRUE(isodep_process_loop(apdu.data(), apdu.size(), resp, resp_len, block, picc));
  ASSERT_EQ(picc.sent.size(), 2);
  ASSERT_EQ(resp_len, 2);
  END_TEST();
}

// ── Runner ───────────────────────────────────────────────────────────────────

int main() {
  printf("ISO-DEP APDU chaining tests\n");

  test_fsc_table();
  test_ats_parsing();
  test_max_payload();

  test_single_frame_exchange();
  test_block_number_alternates_across_calls();
  test_response_needs_status_word();

  test_wtx_is_granted_and_echoed();
  test_endless_wtx_gives_up();
  test_wtx_limit_is_40();
  test_wtx_up_to_limit_succeeds();
  test_wtx_one_past_limit_fails();
  test_wtx_limit_applies_per_frame();
  test_wtx_budget_allows_many_short_waits();
  test_wtx_budget_expires();
  test_wtx_budget_default_is_five_seconds();
  test_wtx_budget_is_per_command();
  test_wtx_budget_survives_clock_wrap();
  test_wtx_budget_stuck_clock_still_terminates();
  test_wtx_budget_no_waits_ignores_clock();
  test_wtx_during_receive_chain();

  test_send_chaining();
  test_send_chaining_exact_multiple();
  test_send_chaining_requires_ack();

  test_receive_chaining();
  test_receive_chaining_respects_capacity();
  test_both_directions_chain();

  test_deselect_is_terminal();
  test_damaged_answer_is_asked_for_again();
  test_one_silence_is_recovered_two_are_not();
  test_recovery_gives_up();
  test_block_the_card_never_got_is_sent_again();
  test_damaged_frame_while_card_chains();
  test_damaged_frame_during_wtx();
  test_lost_ack_while_we_chain();
  test_card_sending_nak_ends_the_exchange();
  test_transceive_failure_propagates();
  test_empty_apdu_rejected();
  test_endless_picc_chaining_terminates();

  test_wrapper_single_frame();
  test_wrapper_bounds_response();
  test_wrapper_now_chains_long_commands();

  printf("\n%d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
