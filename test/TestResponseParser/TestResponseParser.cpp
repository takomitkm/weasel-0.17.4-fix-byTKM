// TestResponseParser.cpp : Defines the entry point for the console application.
//

#include "stdafx.h"
#include <boost/detail/lightweight_test.hpp>
#include <ResponseParser.h>
#include <WeaselIPC.h>
#include <string>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>
#include <future>
#include <functional>
#include <cwchar>
#include <boost/archive/text_wiarchive.hpp>
#include <boost/archive/text_woarchive.hpp>
#include <IpcFaultReporter.h>
#include <PipeChannel.h>
#include "../../WeaselIPC/Deserializer.h"
// Serialize a small CandidateInfo the same way the server does
// (boost text_woarchive).
static std::wstring SerializeCandidateInfo(int candies_n,
                                           int highlighted,
                                           int current_page,
                                           int total_pages) {
  weasel::CandidateInfo info;
  for (int i = 0; i < candies_n; ++i) {
    weasel::Text cand;
    cand.str = L"candidate";
    info.candies.push_back(cand);
  }
  info.highlighted = highlighted;
  info.currentPage = current_page;
  info.totalPages = total_pages;
  std::wstringstream ss;
  {
    boost::archive::text_woarchive oa(ss);
    oa << info;
  }
  return ss.str();
}

// Helper: cut a payload two thirds in and trim back to the last space, so the
// stream ends between tokens (same recipe as
// truncated_candidate_transaction_commits_nothing).
static std::wstring TruncatePayload(const std::wstring& payload) {
  std::wstring cut = payload;
  cut.resize(cut.size() * 2 / 3);
  std::wstring::size_type last_space = cut.rfind(L' ');
  if (last_space != std::wstring::npos && last_space > 0)
    cut.resize(last_space);
  return cut;
}

void test_1() {
  WCHAR resp[] = L"action=noop\n";
  DWORD len = wcslen(resp);
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);
  parser(resp, len);
  BOOST_TEST(commit.empty());
  BOOST_TEST(ctx.empty());
}

void test_2() {
  WCHAR resp[] =
      L"action=commit\n"
      L"commit=教這句話上屏=3.14\n";
  DWORD len = wcslen(resp);
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  ctx.aux.str = L"從前的值";
  weasel::ResponseParser parser(&commit, &ctx, &status);
  parser(resp, len);
  BOOST_TEST(commit == L"教這句話上屏=3.14");
  BOOST_TEST(ctx.preedit.empty());
  BOOST_TEST(ctx.aux.str == L"從前的值");
  BOOST_TEST(ctx.cinfo.candies.empty());
}

void test_3() {
  WCHAR resp[] =
      L"action=ctx\n"
      L"ctx.preedit=寫作串=3.14\n"
      L"ctx.aux=sie'zuoh'chuan=3.14\n";
  DWORD len = wcslen(resp);
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);
  parser(resp, len);
  BOOST_TEST(commit.empty());
  BOOST_TEST(ctx.preedit.str == L"寫作串=3.14");
  BOOST_TEST(ctx.preedit.attributes.empty());
  BOOST_TEST(ctx.aux.str == L"sie'zuoh'chuan=3.14");
}

void test_4() {
  // ctx.cand carries one whole serialized CandidateInfo; the per-field
  // ctx.cand.length/.0/.1 keys belong to the old protocol and are not read.
  weasel::CandidateInfo expected;
  weasel::Text cand0;
  cand0.str = L"候選甲";
  weasel::Text cand1;
  cand1.str = L"候選乙";
  expected.candies.push_back(cand0);
  expected.candies.push_back(cand1);
  expected.highlighted = 1;
  expected.currentPage = 0;
  expected.totalPages = 1;

  std::wstringstream ss;
  {
    boost::archive::text_woarchive oa(ss);
    oa << expected;
  }

  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);
  parser.Feed(L"action=commit,ctx");
  parser.Feed(L"ctx.preedit=候選乙=3.14");
  parser.Feed(L"ctx.preedit.cursor=0,3");
  parser.Feed(L"ctx.cand=" + ss.str());
  BOOST_TEST(commit.empty());
  BOOST_TEST(ctx.preedit.str == L"候選乙=3.14");
  BOOST_ASSERT(1 == ctx.preedit.attributes.size());
  weasel::TextAttribute attr0 = ctx.preedit.attributes[0];
  BOOST_TEST_EQ(weasel::HIGHLIGHTED, attr0.type);
  BOOST_TEST_EQ(0, attr0.range.start);
  BOOST_TEST_EQ(3, attr0.range.end);
  BOOST_TEST(ctx.aux.empty());
  weasel::CandidateInfo& c = ctx.cinfo;
  BOOST_ASSERT(2 == c.candies.size());
  BOOST_TEST(c.candies[0].str == L"候選甲");
  BOOST_TEST(c.candies[1].str == L"候選乙");
  BOOST_TEST_EQ(1, c.highlighted);
  BOOST_TEST_EQ(0, c.currentPage);
  BOOST_TEST_EQ(1, c.totalPages);
}

// TryDeserialize reports failure for a malformed archive body, but it is NOT a
// transaction: it runs `ia >> t` directly on the caller's object, so a body
// that fails part-way through can leave `t` half-updated. This case is rejected
// before any member is assigned, so `target` happens to stay equal to
// `original` -- that equality is a property of this input, not a contract of
// TryDeserialize. The transactional guarantee lives in the call sites, which
// deserialize into a temporary and publish only on success (see the
// malformed_ctx_cand and malformed_style cases below). no_header keeps archive
// construction out of the test: only the `ia >> t` step is under test here.
void try_deserialize_reports_failure_without_transaction() {
  weasel::CandidateInfo original;
  original.currentPage = 3;
  original.totalPages = 7;
  original.highlighted = 2;
  weasel::Text keep;
  keep.str = L"keep me";
  original.candies.push_back(keep);

  weasel::CandidateInfo target = original;
  std::wstringstream ss(L"not a serialized CandidateInfo");
  boost::archive::text_wiarchive ia(ss, boost::archive::no_header);

  BOOST_TEST(!weasel::TryDeserialize(ia, target));
  // Incidental to this input (it fails on the first extraction), not a rollback
  // performed by TryDeserialize.
  BOOST_TEST(target == original);
}

// A malformed ctx.cand value goes through the real ResponseParser dispatch.
// _StoreCand must swallow the exception and leave the previous cinfo intact.
void malformed_ctx_cand_keeps_previous_cinfo() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);
  parser.Feed(L"action=ctx");

  weasel::Text keep;
  keep.str = L"keep me";
  ctx.cinfo.candies.push_back(keep);
  ctx.cinfo.currentPage = 5;
  const weasel::CandidateInfo before = ctx.cinfo;

  parser.Feed(L"ctx.cand=not-a-boost-archive");

  BOOST_TEST(ctx.cinfo == before);
  BOOST_TEST(commit.empty());
}

// Same guarantee for the style deserializer.
void malformed_style_keeps_previous_values() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::UIStyle style;
  style.font_point = 42;
  style.font_face = L"original-face";
  const int font_point_before = style.font_point;
  const std::wstring font_face_before = style.font_face;

  weasel::ResponseParser parser(&commit, &ctx, &status, NULL, &style);
  parser.Feed(L"action=style");
  parser.Feed(L"style=not-a-boost-archive");

  BOOST_TEST_EQ(font_point_before, style.font_point);
  BOOST_TEST(font_face_before == style.font_face);
}

// The transactional change must still publish a well-formed archive.
void transactional_store_publishes_valid_archive() {
  weasel::CandidateInfo expected;
  weasel::Text cand;
  cand.str = L"candidate-one";
  expected.candies.push_back(cand);
  expected.highlighted = 0;
  expected.currentPage = 1;
  expected.totalPages = 2;

  std::wstringstream ss;
  {
    boost::archive::text_woarchive oa(ss);
    oa << expected;
  }
  const std::wstring payload = ss.str();
  BOOST_ASSERT(payload.size() > 20);

  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);
  parser.Feed(L"action=ctx");
  parser.Feed(L"ctx.cand=" + payload);

  BOOST_ASSERT(1 == ctx.cinfo.candies.size());
  BOOST_TEST(ctx.cinfo.candies[0].str == L"candidate-one");
  BOOST_TEST_EQ(1, ctx.cinfo.currentPage);
  BOOST_TEST_EQ(2, ctx.cinfo.totalPages);
}

// The outermost IPC barrier converts a throwing handler into `false`
// instead of letting the exception reach the caller / TSF callback.
void pipe_channel_swallows_handler_exception() {
  weasel::PipeChannel<DWORD> channel(
      std::wstring(L"\\\\.\\pipe\\weasel-p2-unused"));
  bool result = channel.HandleResponseData([](LPWSTR, UINT) -> bool {
    throw std::runtime_error("simulated IPC version mismatch");
  });
  BOOST_TEST(!result);
}

// After a swallowed handler exception the same channel must keep working:
// the next edit session (next response) goes through normally.
void pipe_channel_handler_recovers_after_exception() {
  weasel::PipeChannel<DWORD> channel(
      std::wstring(L"\\\\.\\pipe\\weasel-p2-unused"));
  BOOST_TEST(!channel.HandleResponseData(
      [](LPWSTR, UINT) -> bool { throw std::runtime_error("first throws"); }));
  BOOST_TEST(
      channel.HandleResponseData([](LPWSTR, UINT) -> bool { return true; }));
  BOOST_TEST(
      channel.HandleResponseData([](LPWSTR, UINT) -> bool { return true; }));
}

// Send failures must be reported, not swallowed. No pipe server exists for
// this name, so every step on the real system fails deterministically:
// _TryConnect throws (CreateFile -> ERROR_FILE_NOT_FOUND), _Ensure reports
// "connect failed" and returns false, Transact proceeds anyway, _Send's write
// fails, and the reconnect retry also fails, reporting
// "write failed again after reconnect" (added by 1016a80) before rethrowing.
// Counters per send: 2 connect failures (initial + reconnect) + 1 retry
// failure = 3. The caller in production (_SendMessage) catches the rethrown
// DWORD, which the catch block below simulates. Floor 3 keeps this red when
// the retry report is reverted (2 connect reports alone == 2 < 3) and red
// when all of 1016a80 is reverted (nothing reported == 0 < 3).
void pipe_send_failure_is_reported_twice() {
  const std::uint64_t before =
      weasel::IpcFaultTotal(weasel::IpcFaultCategory::PipeError);
  weasel::PipeMessage req{WEASEL_IPC_ECHO, 0, 0};
  weasel::PipeChannel<weasel::PipeMessage> channel(
      std::wstring(L"\\\\.\\pipe\\weasel-retry-fail-noserver"));
  channel << L"action=session\n";
  channel << L"session.client_app=test\n";
  try {
    channel.Transact(req);  // rethrows the pipe error DWORD
  } catch (...) {
    // The send is dropped; count it.
  }
  const std::uint64_t after =
      weasel::IpcFaultTotal(weasel::IpcFaultCategory::PipeError);
  BOOST_TEST(after - before >= 3);
}

// The transactional commit in _StoreCand is what actually protects the previous
// state: this body is a real serialized CandidateInfo cut off well past the
// archive header, so extraction succeeds for the leading members and only fails
// later on. Without the temporary plus the commit-on-success in _StoreCand,
// those already-read members would have overwritten cinfo before the failure
// was noticed.
void truncated_candidate_transaction_commits_nothing() {
  weasel::CandidateInfo serialized;
  for (int i = 0; i < 6; ++i) {
    weasel::Text cand;
    cand.str = L"truncated-candidate";
    serialized.candies.push_back(cand);
  }
  serialized.highlighted = 3;
  serialized.currentPage = 4;
  serialized.totalPages = 5;

  std::wstringstream ss;
  {
    boost::archive::text_woarchive oa(ss);
    oa << serialized;
  }
  std::wstring payload = ss.str();
  BOOST_ASSERT(payload.size() > 120);
  // Cut two thirds in: past the header, inside the candidate list. Trim back to
  // the last space so the stream ends between tokens rather than mid-token,
  // which keeps the failure a plain input-stream error instead of a bogus
  // length field.
  payload.resize(payload.size() * 2 / 3);
  std::wstring::size_type last_space = payload.rfind(L' ');
  if (last_space != std::wstring::npos && last_space > 0)
    payload.resize(last_space);

  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::Text keep;
  keep.str = L"keep me";
  ctx.cinfo.candies.push_back(keep);
  ctx.cinfo.currentPage = 9;
  const weasel::CandidateInfo before = ctx.cinfo;

  weasel::ResponseParser parser(&commit, &ctx, &status);
  parser.Feed(L"action=ctx");
  parser.Feed(L"ctx.cand=" + payload);

  BOOST_TEST(ctx.cinfo == before);
}

// ---- Protocol version handshake (fix/ipc-version-handshake) ----

// The server's protocol.version line is tracked even when no other
// deserializer is active.
void protocol_version_line_is_parsed() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);
  parser.Feed(L"protocol.version=1");
  BOOST_TEST_EQ(WEASEL_IPC_PROTOCOL_VERSION, parser.server_protocol_version);
  BOOST_TEST(parser.protocol_version_state ==
             weasel::ProtocolVersionState::Valid);
}

// Whatever the compiled-in constant is, the parser reports verbatim what the
// server sent; the comparison against the client constant happens elsewhere.
void protocol_version_reported_verbatim() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);
  parser.Feed(L"protocol.version=42");
  BOOST_TEST_EQ(42, parser.server_protocol_version);
}

// An old server without the handshake leaves the field at -1.
void absent_protocol_version_is_minus_one() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);
  parser.Feed(L"action=noop");
  BOOST_TEST_EQ(-1, parser.server_protocol_version);
  BOOST_TEST(parser.protocol_version_state ==
             weasel::ProtocolVersionState::Missing);
}

// A malformed version value is rejected as invalid instead of guessing.
void malformed_protocol_version_is_invalid() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);
  parser.Feed(L"protocol.version=not-a-number");
  BOOST_TEST_EQ(-1, parser.server_protocol_version);
  BOOST_TEST(parser.protocol_version_state ==
             weasel::ProtocolVersionState::Invalid);

  weasel::ResponseParser parser2(&commit, &ctx, &status);
  parser2.Feed(L"protocol.version=1garbage");
  BOOST_TEST_EQ(-1, parser2.server_protocol_version);
  BOOST_TEST(parser2.protocol_version_state ==
             weasel::ProtocolVersionState::Invalid);
}

// Only a plain non-negative decimal is accepted. A negative value must not
// share the -1 "absent" sentinel, and surrounding whitespace/signs are not
// part of the version grammar.
void non_decimal_protocol_version_is_absent() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;

  weasel::ResponseParser negative(&commit, &ctx, &status);
  negative.Feed(L"protocol.version=-1");
  BOOST_TEST_EQ(-1, negative.server_protocol_version);

  weasel::ResponseParser leading_space(&commit, &ctx, &status);
  leading_space.Feed(L"protocol.version= 1");
  BOOST_TEST_EQ(-1, leading_space.server_protocol_version);

  weasel::ResponseParser trailing_space(&commit, &ctx, &status);
  trailing_space.Feed(L"protocol.version=1 ");
  BOOST_TEST_EQ(-1, trailing_space.server_protocol_version);

  weasel::ResponseParser plus_sign(&commit, &ctx, &status);
  plus_sign.Feed(L"protocol.version=+1");
  BOOST_TEST_EQ(-1, plus_sign.server_protocol_version);
}

// A version outside the int field's range is rejected rather than wrapped.
void out_of_range_protocol_version_is_absent() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;

  weasel::ResponseParser at_max(&commit, &ctx, &status);
  at_max.Feed(L"protocol.version=2147483647");
  BOOST_TEST_EQ(2147483647, at_max.server_protocol_version);

  weasel::ResponseParser too_large(&commit, &ctx, &status);
  too_large.Feed(L"protocol.version=2147483648");
  BOOST_TEST_EQ(-1, too_large.server_protocol_version);

  weasel::ResponseParser huge(&commit, &ctx, &status);
  huge.Feed(L"protocol.version=99999999999999999999");
  BOOST_TEST_EQ(-1, huge.server_protocol_version);
}

// The handshake line flows through the full operator() path and does not
// disturb parsing of the action lines that follow it.
void handshake_line_does_not_disturb_action_parsing() {
  WCHAR resp[] =
      L"protocol.version=1\n"
      L"action=commit\n"
      L"commit=\x4f60\x597d\n"
      L".\n";
  DWORD len = wcslen(resp);
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);
  const bool ok = parser(resp, len);
  BOOST_TEST(ok);
  BOOST_TEST_EQ(WEASEL_IPC_PROTOCOL_VERSION, parser.server_protocol_version);
  BOOST_TEST(commit == L"\x4f60\x597d");
}

// A response that ends right after a newline, with no "." terminator, makes
// getline fail inside the loop -- the early-return path in the original code.
// The version observed so far must still be available, and the parse must
// still report failure. Diagnostics used to be skipped entirely here.
void truncated_response_keeps_protocol_version() {
  WCHAR resp[] =
      L"protocol.version=1\n"
      L"action=commit\n"
      L"commit=abc\n";
  DWORD len = wcslen(resp);
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);

  const bool ok = parser(resp, len);
  BOOST_TEST(!ok);
  BOOST_TEST_EQ(1, parser.server_protocol_version);
  BOOST_TEST(parser.protocol_version_state ==
             weasel::ProtocolVersionState::Valid);
}

// Same early-return path, but the response was cut before the version line:
// the field stays at -1 so the report can say "truncated before
// protocol.version" rather than blaming an old server.
void truncation_before_version_line_is_distinguished() {
  WCHAR resp[] =
      L"action=commit\n"
      L"commit=abc\n";
  DWORD len = wcslen(resp);
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);

  const bool ok = parser(resp, len);
  BOOST_TEST(!ok);
  BOOST_TEST_EQ(-1, parser.server_protocol_version);
  BOOST_TEST(parser.protocol_version_state ==
             weasel::ProtocolVersionState::Missing);
}

// A fresh parser per response must classify each response independently: the
// missing / invalid states are per-response even though the debug warnings are
// deduplicated at process scope.
void repeated_responses_classify_independently() {
  WCHAR old_server[] =
      L"action=noop\n"
      L".\n";
  WCHAR bad_version[] =
      L"protocol.version=1garbage\n"
      L"action=noop\n"
      L".\n";
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;

  weasel::ResponseParser first(&commit, &ctx, &status);
  BOOST_TEST(first(old_server, wcslen(old_server)));
  BOOST_TEST(first.protocol_version_state ==
             weasel::ProtocolVersionState::Missing);

  weasel::ResponseParser second(&commit, &ctx, &status);
  // Since the version gate moved ahead of the payload phase, a malformed
  // version value refuses the whole response: the lines after it are never
  // dispatched (was: parsed anyway and only diagnosed).
  BOOST_TEST(!second(bad_version, wcslen(bad_version)));
  BOOST_TEST(second.protocol_version_state ==
             weasel::ProtocolVersionState::Invalid);
  BOOST_TEST(commit.empty());

  weasel::ResponseParser third(&commit, &ctx, &status);
  BOOST_TEST(third(old_server, wcslen(old_server)));
  BOOST_TEST(third.protocol_version_state ==
             weasel::ProtocolVersionState::Missing);
}

// ---- duplicate protocol.version regressions ----
// A protocol version field must appear at most once. The server emits exactly
// one today; these cases keep a corrupt/mixed server from smuggling a payload
// past the version gate with a second, friendlier version line.
static std::wstring DuplicateVersionResponse(const std::wstring& first,
                                             const std::wstring& second,
                                             const std::wstring& business) {
  return L"protocol.version=" + first + L"\n" + L"protocol.version=" + second +
         L"\n" + business + L".\n";
}

void duplicate_version_unsupported_then_valid_refuses_payload() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  std::wstring resp = DuplicateVersionResponse(
      L"999", L"1", L"action=ctx\nctx.preedit=should-not-apply\n");
  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(!parser(&resp[0], (UINT)resp.size()));
  BOOST_TEST(parser.protocol_version_state ==
             weasel::ProtocolVersionState::Duplicate);
  BOOST_TEST(ctx.preedit.empty());
}

void duplicate_version_valid_then_unsupported_refuses_payload() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  std::wstring resp = DuplicateVersionResponse(
      L"1", L"999", L"action=ctx\nctx.preedit=should-not-apply\n");
  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(!parser(&resp[0], (UINT)resp.size()));
  BOOST_TEST(parser.protocol_version_state ==
             weasel::ProtocolVersionState::Duplicate);
  BOOST_TEST(ctx.preedit.empty());
}

void duplicate_identical_versions_refuse_payload() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  std::wstring resp = DuplicateVersionResponse(
      L"1", L"1", L"action=commit\ncommit=should-not-apply\n");
  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(!parser(&resp[0], (UINT)resp.size()));
  BOOST_TEST(parser.protocol_version_state ==
             weasel::ProtocolVersionState::Duplicate);
  BOOST_TEST(commit.empty());
}

void duplicate_version_malformed_then_valid_refuses_payload() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  std::wstring resp = DuplicateVersionResponse(
      L"1x", L"1", L"action=ctx\nctx.preedit=should-not-apply\n");
  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(!parser(&resp[0], (UINT)resp.size()));
  BOOST_TEST(parser.protocol_version_state ==
             weasel::ProtocolVersionState::Duplicate);
  BOOST_TEST(ctx.preedit.empty());
}

void feed_rejects_duplicate_protocol_version() {
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(parser.Feed(L"protocol.version=1"));
  BOOST_TEST(!parser.Feed(L"protocol.version=1"));
  BOOST_TEST(parser.protocol_version_state ==
             weasel::ProtocolVersionState::Duplicate);
}

// ---- version gating: the payload is refused before any deserialization ----

// A well-formed but unknown version refuses the payload: the business lines
// after the header are never dispatched, not even the valid ones.
void unsupported_version_refuses_the_payload() {
  std::wstring resp =
      L"protocol.version=42\n"
      L"action=ctx,status\n"
      L"ctx.preedit=should-not-apply\n"
      L"status.composing=1\n"
      L".\n";

  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  status.composing = false;

  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(!parser(&resp[0], (UINT)resp.size()));
  BOOST_TEST(parser.protocol_version_state ==
             weasel::ProtocolVersionState::Unsupported);
  BOOST_TEST_EQ(42, parser.server_protocol_version);
  // Nothing below the header was deserialized.
  BOOST_TEST(ctx.preedit.empty());
  BOOST_TEST(!status.composing);
  BOOST_TEST(commit.empty());
}

// The matching version parses normally.
void matching_version_parses_the_payload() {
  const std::wstring payload = SerializeCandidateInfo(1, 0, 0, 1);
  std::wstring resp =
      L"protocol.version=1\n"
      L"action=ctx\n"
      L"ctx.cand=" +
      payload +
      L"\n"
      L".\n";

  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;

  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(parser(&resp[0], (UINT)resp.size()));
  BOOST_TEST(parser.protocol_version_state ==
             weasel::ProtocolVersionState::Valid);
  BOOST_TEST_EQ(WEASEL_IPC_PROTOCOL_VERSION, parser.server_protocol_version);
  BOOST_ASSERT(1 == ctx.cinfo.candies.size());
}

// A malformed version value refuses the payload as well: nothing after the
// header is dispatched.
void malformed_version_refuses_the_payload() {
  std::wstring resp =
      L"protocol.version=1x\n"
      L"action=ctx\n"
      L"ctx.preedit=should-not-apply\n"
      L".\n";

  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;

  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(!parser(&resp[0], (UINT)resp.size()));
  BOOST_TEST(parser.protocol_version_state ==
             weasel::ProtocolVersionState::Invalid);
  BOOST_TEST(ctx.preedit.empty());
}

// An empty version value is malformed, not missing.
void empty_version_value_is_invalid_and_refuses_the_payload() {
  std::wstring resp =
      L"protocol.version=\n"
      L"action=ctx\n"
      L"ctx.preedit=should-not-apply\n"
      L".\n";

  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;

  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(!parser(&resp[0], (UINT)resp.size()));
  BOOST_TEST(parser.protocol_version_state ==
             weasel::ProtocolVersionState::Invalid);
  BOOST_TEST(ctx.preedit.empty());
}

// A stream that dies before even one complete line is reported as truncated,
// not as an old server.
void truncated_stream_before_header_is_reported() {
  WCHAR resp[] = L"protocol.version=1";  // no newline: the line never completes
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;

  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(!parser(resp, (UINT)wcslen(resp)));
  BOOST_TEST(parser.protocol_version_state ==
             weasel::ProtocolVersionState::Truncated);
  BOOST_TEST(ctx.empty());
}

// The header phase keeps scanning until the first business line, so a version
// line that arrives after the action header still gates the payload.
void version_line_after_action_header_still_gates() {
  std::wstring refused =
      L"action=ctx\n"
      L"protocol.version=42\n"
      L"ctx.preedit=should-not-apply\n"
      L".\n";
  std::wstring accepted =
      L"action=ctx\n"
      L"protocol.version=1\n"
      L"ctx.preedit=fine\n"
      L".\n";

  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;

  weasel::ResponseParser first(&commit, &ctx, &status);
  BOOST_TEST(!first(&refused[0], (UINT)refused.size()));
  BOOST_TEST(first.protocol_version_state ==
             weasel::ProtocolVersionState::Unsupported);
  BOOST_TEST(ctx.preedit.empty());

  weasel::ResponseParser second(&commit, &ctx, &status);
  BOOST_TEST(second(&accepted[0], (UINT)accepted.size()));
  BOOST_TEST(second.protocol_version_state ==
             weasel::ProtocolVersionState::Valid);
  BOOST_TEST(ctx.preedit.str == L"fine");
}

// ---- response-level error propagation ----
// A deserialization failure must reach the response result. operator() is
// what DoEditSession sees as `ok`, so every case below asserts the parser's
// own return value: a swallowed exception must not surface as success.

// Requirement 1: a legal CandidateInfo inside a full response parses and the
// response reports success.
void full_response_with_valid_candidate_reports_success() {
  const std::wstring payload = SerializeCandidateInfo(2, 1, 0, 1);
  std::wstring resp =
      L"action=ctx\n"
      L"ctx.preedit=valid\n"
      L"ctx.cand=" +
      payload +
      L"\n"
      L".\n";

  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);

  BOOST_TEST(parser(&resp[0], (UINT)resp.size()));
  BOOST_TEST(ctx.preedit.str == L"valid");
  BOOST_ASSERT(2 == ctx.cinfo.candies.size());
  BOOST_TEST_EQ(1, ctx.cinfo.highlighted);
  BOOST_TEST_EQ(1, ctx.cinfo.totalPages);
}

// Requirement 2 + 7: a truncated CandidateInfo fails the WHOLE response and
// the previous cinfo is untouched.
void truncated_candidate_fails_the_whole_response() {
  const std::wstring payload =
      TruncatePayload(SerializeCandidateInfo(6, 3, 4, 5));
  std::wstring resp =
      L"action=ctx\n"
      L"ctx.cand=" +
      payload +
      L"\n"
      L".\n";

  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::Text keep;
  keep.str = L"keep me";
  ctx.cinfo.candies.push_back(keep);
  ctx.cinfo.currentPage = 9;
  const weasel::CandidateInfo before = ctx.cinfo;

  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(!parser(&resp[0], (UINT)resp.size()));
  BOOST_TEST(ctx.cinfo == before);
}

// Requirement 3: garbage instead of a serialized archive fails the whole
// response.
void garbage_candidate_fails_the_whole_response() {
  std::wstring resp =
      L"action=ctx\n"
      L"ctx.cand=not-a-boost-archive\n"
      L".\n";

  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  const weasel::CandidateInfo before = ctx.cinfo;

  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(!parser(&resp[0], (UINT)resp.size()));
  BOOST_TEST(ctx.cinfo == before);
}

// Requirement 4: a legal UIStyle inside a full response parses and reports
// success.
void full_response_with_valid_style_reports_success() {
  weasel::UIStyle expected;
  expected.font_point = 21;
  expected.font_face = L"test-face";
  std::wstringstream ss;
  {
    boost::archive::text_woarchive oa(ss);
    oa << expected;
  }

  std::wstring resp =
      L"action=style\n"
      L"style=" +
      ss.str() +
      L"\n"
      L".\n";

  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::UIStyle style;
  style.font_point = 12;
  style.font_face = L"original-face";

  weasel::ResponseParser parser(&commit, &ctx, &status, NULL, &style);
  BOOST_TEST(parser(&resp[0], (UINT)resp.size()));
  BOOST_TEST_EQ(21, style.font_point);
  BOOST_TEST(style.font_face == L"test-face");
}

// Requirement 5 + 7: a truncated UIStyle fails the whole response and keeps
// the previous style values.
void truncated_style_fails_the_whole_response_and_keeps_previous_style() {
  weasel::UIStyle newer;
  newer.font_point = 21;
  newer.font_face = L"test-face";
  std::wstringstream ss;
  {
    boost::archive::text_woarchive oa(ss);
    oa << newer;
  }
  std::wstring payload = TruncatePayload(ss.str());
  BOOST_ASSERT(payload.size() > 20);

  std::wstring resp =
      L"action=style\n"
      L"style=" +
      payload +
      L"\n"
      L".\n";

  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::UIStyle style;
  style.font_point = 12;
  style.font_face = L"original-face";

  weasel::ResponseParser parser(&commit, &ctx, &status, NULL, &style);
  BOOST_TEST(!parser(&resp[0], (UINT)resp.size()));
  BOOST_TEST_EQ(12, style.font_point);
  BOOST_TEST(style.font_face == L"original-face");
}

// Requirements 6 + 8: lines before the failing line keep their effects, the
// failing line commits nothing, and lines after it are never dispatched.
void failed_line_stops_processing_and_keeps_valid_prefix() {
  std::wstring resp =
      L"action=ctx,status,commit\n"
      L"ctx.preedit=valid-prefix\n"
      L"ctx.cand=not-a-boost-archive\n"
      L"status.composing=1\n"
      L"commit=should-not-commit\n"
      L".\n";

  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  status.composing = false;
  ctx.cinfo.currentPage = 9;

  weasel::ResponseParser parser(&commit, &ctx, &status);
  BOOST_TEST(!parser(&resp[0], (UINT)resp.size()));
  // Valid prefix survives.
  BOOST_TEST(ctx.preedit.str == L"valid-prefix");
  // The failing ctx.cand committed nothing.
  BOOST_TEST(ctx.cinfo.candies.empty());
  BOOST_TEST_EQ(9, ctx.cinfo.currentPage);
  // Lines after the failure were never dispatched.
  BOOST_TEST(!status.composing);
  BOOST_TEST(commit.empty());
}

// Requirement 9: the next valid response is processed normally after a
// failed one; the failure leaves no sticky state in the target objects.
void parser_processes_next_valid_response_after_failure() {
  std::wstring bad_resp =
      L"action=ctx\n"
      L"ctx.cand=not-a-boost-archive\n"
      L".\n";
  const std::wstring payload = SerializeCandidateInfo(1, 0, 0, 1);
  std::wstring good_resp =
      L"action=ctx\n"
      L"ctx.cand=" +
      payload +
      L"\n"
      L".\n";

  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  ctx.cinfo.currentPage = 7;

  weasel::ResponseParser parser1(&commit, &ctx, &status);
  BOOST_TEST(!parser1(&bad_resp[0], (UINT)bad_resp.size()));
  BOOST_TEST(ctx.cinfo.candies.empty());

  weasel::ResponseParser parser2(&commit, &ctx, &status);
  BOOST_TEST(parser2(&good_resp[0], (UINT)good_resp.size()));
  BOOST_ASSERT(1 == ctx.cinfo.candies.size());
  BOOST_TEST(ctx.cinfo.candies[0].str == L"candidate");
  BOOST_TEST_EQ(0, ctx.cinfo.currentPage);
  BOOST_TEST_EQ(1, ctx.cinfo.totalPages);
}

// ---- receive framing regressions ----
// The parser must observe only bytes belonging to the current response. The
// receive length is now carried explicitly in the channel context; with zero
// bytes the handler cannot see stale body data left by a previous message.
void channel_receive_length_limits_handler_window() {
  weasel::PipeChannel<DWORD> channel(
      std::wstring(L"\\\\.\\pipe\\weasel-recv-length-unused"));
  static const std::wstring first(L"action=commit\ncommit=stale\n.\n");
  channel.SetReceiveSizeForTest(first.size() * sizeof(wchar_t));
  // Stateless lambdas stay convertible to the `if (!handler)` check in
  // HandleResponseData under MSVC.
  BOOST_TEST(channel.HandleResponseData([](LPWSTR buffer, UINT length) {
    BOOST_TEST_EQ(
        (UINT)(sizeof(L"action=commit\ncommit=stale\n.\n") / sizeof(wchar_t) -
               1),
        length);
    BOOST_TEST(buffer != nullptr);
    return true;
  }));

  channel.SetReceiveSizeForTest(0);
  BOOST_TEST(channel.HandleResponseData([](LPWSTR, UINT length) {
    BOOST_TEST_EQ(0U, length);
    return true;
  }));
}

// Oversized outbound bodies must be rejected before any bytes are written.
// No server is listening at this pipe name, so a successful write/reconnect
// cannot be hidden by a real endpoint.
void oversized_send_is_rejected_and_reported() {
  const std::uint64_t before =
      weasel::IpcFaultTotal(weasel::IpcFaultCategory::ProtocolError);
  weasel::PipeChannel<weasel::PipeMessage> channel(
      std::wstring(L"\\\\.\\pipe\\weasel-oversize-send-noserver"));
  const std::wstring too_large(40000, L'x');  // > 64 KiB / 2 bytes
  channel << too_large << L"\n";
  weasel::PipeMessage req{WEASEL_IPC_ECHO, 0, 0};
  bool threw = false;
  try {
    channel.Transact(req);
  } catch (const DWORD&) {
    threw = true;
  } catch (...) {
    threw = true;
  }
  BOOST_TEST(threw);
  BOOST_TEST(weasel::IpcFaultTotal(weasel::IpcFaultCategory::ProtocolError) >=
             before + 1);
}

#ifdef _WIN32
// ---------------------------------------------------------------------------
// Loopback named-pipe harness.
//
// These tests drive the PRODUCTION receive/send paths over a real message-mode
// named pipe: the client side is a PipeChannel<PipeMessage> exactly as
// WeaselClientImpl uses it (Connect / Transact / HandleResponseData), and the
// server side is a raw Win32 endpoint that scripts one pipe instance per
// connection. No mocks and no synthetic ReadFile/WriteFile: every test below
// exercises the real CreateNamedPipe/CreateFile/ReadFile/WriteFile contract.
//
// A response message is [DWORD result][UTF-16LE body]; the body is the
// line-based text the production ResponseParser consumes ("protocol.version="
// and "action=" lines terminated by a lone "." line).
// ---------------------------------------------------------------------------

namespace {

struct PipeConnSpec {
  // Response message written after the request is read. Empty with
  // write_response == true means "write nothing" (a header-only response is
  // the caller's responsibility to encode as 4 bytes).
  std::vector<char> response;
  // false = accept the connection, read the request, then disconnect WITHOUT
  // writing a response (a broken round trip).
  bool write_response;
  // false = after writing this response, hold the pipe open without reading
  // further (a desynchronized stream the client must abandon); the handle is
  // closed when the server finishes.
  bool close_after_write;

  PipeConnSpec() : write_response(true), close_after_write(true) {}
};

struct PipeConnResult {
  BOOL read_ok;
  DWORD read_err;
  DWORD request_bytes;
  BOOL write_ok;
  DWORD write_err;

  PipeConnResult()
      : read_ok(FALSE),
        read_err(0),
        request_bytes(0),
        write_ok(FALSE),
        write_err(0) {}
};

// A unique pipe name per invocation so tests never collide with a real
// WeaselNamedPipe or with each other when run in the same process.
std::wstring UniquePipeName(const wchar_t* tag) {
  static LONG counter = 0;
  wchar_t buf[256];
  swprintf(buf, 256, L"\\\\.\\pipe\\weasel-lp-%s-%lu-%ld", tag,
           (unsigned long)GetCurrentProcessId(),
           InterlockedIncrement(&counter));
  return buf;
}

// The server side of the harness. Runs on its own thread; one outer entry per
// client connection (a reconnecting client opens a fresh connection), and each
// connection loops over its response specs exactly like the production server
// (read one request, write one response, repeat) -- so a multi-response
// connection is a single long-lived pipe, not N separate instances.
//
// Per spec:
//   write_response == false  -> accept, read the request, then break the
//                               connection (DisconnectNamedPipe + CloseHandle,
//                               like the production server's failure path).
//   close_after_write == true -> write the response, then close the server
//                               handle WITHOUT DisconnectNamedPipe (unread
//                               response bytes stay readable; probe-verified
//                               that DisconnectNamedPipe discards them and
//                               surfaces ERROR_BROKEN_PIPE). This is the last
//                               spec of a connection.
//   close_after_write == false -> write the response and continue reading the
//                               next spec on the same connection (mid-
//                               connection spec), OR, if this is the last spec,
//                               hold the pipe open without reading further (a
//                               desynchronized stream the client must abandon).
//                               Held handles are closed after all connections
//                               have been served.
std::vector<std::vector<PipeConnResult> > RunLoopbackServer(
    const std::wstring& name,
    const std::vector<std::vector<PipeConnSpec> >& connections,
    DWORD request_buf,
    DWORD pipe_buf,
    std::vector<std::promise<void> >* ready) {
  std::vector<std::vector<PipeConnResult> > results(connections.size());
  std::vector<HANDLE> held;
  for (size_t c = 0; c < connections.size(); ++c) {
    HANDLE pipe = CreateNamedPipeW(
        name.c_str(), PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
        PIPE_UNLIMITED_INSTANCES, pipe_buf, pipe_buf, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
      PipeConnResult fail;
      fail.read_err = GetLastError();
      results[c].push_back(fail);
      if (ready && c < ready->size())
        (*ready)[c].set_value();
      break;
    }
    // Signal that this instance is listening so the client cannot race
    // CreateFile against it (a too-early CreateFile yields FILE_NOT_FOUND and
    // the client would have to rely on its own reconnect retry).
    if (ready && c < ready->size())
      (*ready)[c].set_value();
    if (!ConnectNamedPipe(pipe, nullptr)) {
      DWORD err = GetLastError();
      if (err != ERROR_PIPE_CONNECTED) {
        PipeConnResult fail;
        fail.read_err = err;
        results[c].push_back(fail);
        CloseHandle(pipe);
        break;
      }
    }
    bool connection_done = false;
    for (size_t i = 0; i < connections[c].size() && !connection_done; ++i) {
      std::vector<char> req(request_buf);
      DWORD n = 0;
      BOOL rok = ReadFile(pipe, req.data(), request_buf, &n, nullptr);
      PipeConnResult r;
      r.read_ok = rok;
      r.read_err = rok ? 0 : GetLastError();
      r.request_bytes = n;
      if (connections[c][i].write_response &&
          !connections[c][i].response.empty()) {
        DWORD w = 0;
        BOOL wok =
            WriteFile(pipe, connections[c][i].response.data(),
                      (DWORD)connections[c][i].response.size(), &w, nullptr);
        r.write_ok = wok;
        r.write_err = wok ? 0 : GetLastError();
      }
      results[c].push_back(r);
      if (!connections[c][i].write_response) {
        // Peer breaks the round trip: like production _FinalizePipe.
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
        connection_done = true;
      } else if (connections[c][i].close_after_write) {
        // Happy-path last response: close without DisconnectNamedPipe so the
        // client's unread bytes stay readable (probe-verified).
        CloseHandle(pipe);
        connection_done = true;
      } else if (i == connections[c].size() - 1) {
        // Last spec with close_after_write == false: hold the pipe open
        // without reading further (desynchronized stream).
        held.push_back(pipe);
        connection_done = true;
      }
      // else: continue reading the next spec on this connection.
    }
  }
  for (size_t i = 0; i < held.size(); ++i) {
    CloseHandle(held[i]);
  }
  return results;
}

// Build a response message: [DWORD result][UTF-16LE body].
std::vector<char> MakeResponse(DWORD result, const std::wstring& body) {
  std::vector<char> bytes;
  bytes.resize(sizeof(DWORD) + body.size() * sizeof(wchar_t));
  memcpy(bytes.data(), &result, sizeof(DWORD));
  memcpy(bytes.data() + sizeof(DWORD), body.data(),
         body.size() * sizeof(wchar_t));
  return bytes;
}

// Handler state: the exact window HandleResponseData hands to the callback and
// the production parser's result over that window.
struct LoopbackCapture {
  UINT length;
  std::wstring text;
  bool parsed;
  LoopbackCapture() : length(0), parsed(false) {}
};

// Largest body a PipeChannel<PipeMessage> can receive: the channel buffer minus
// the DWORD result that _Receive reads first.
const size_t kLpClientMaxBodyWchar =
    (64 * 1024 - sizeof(DWORD)) / sizeof(wchar_t);  // 32766

// A valid body for the production parser; `payload` is the line payload.
std::wstring MakeValidBody(const std::wstring& payload) {
  return L"protocol.version=1\naction=ctx\nctx.preedit=" + payload + L"\n.\n";
}

// Drive one full client round trip (Transact + HandleResponseData), capturing
// the handler window and parsing it with the production parser.
struct LoopbackRoundTrip {
  bool transact_ok;
  DWORD result;
  LoopbackCapture cap;
  bool handler_ok;
  LoopbackRoundTrip() : transact_ok(false), result(0), handler_ok(false) {}
};

LoopbackRoundTrip DoRoundTrip(weasel::PipeChannel<weasel::PipeMessage>& channel,
                              weasel::PipeMessage& req) {
  LoopbackRoundTrip trip;
  try {
    trip.result = channel.Transact(req);
    trip.transact_ok = true;
  } catch (...) {
    trip.transact_ok = false;
  }
  std::wstring commit;
  weasel::Context ctx;
  weasel::Status status;
  weasel::ResponseParser parser(&commit, &ctx, &status);
  // std::function is bool-convertible, which HandleResponseData's `if
  // (!handler)` check requires; a capturing lambda is not. This mirrors the
  // production ResponseHandler typedef.
  std::function<bool(LPWSTR, UINT)> handler = [&](LPWSTR buf,
                                                  UINT len) -> bool {
    trip.cap.length = len;
    trip.cap.text.assign(buf, len);
    trip.cap.parsed = parser(buf, len);
    return trip.cap.parsed;
  };
  trip.handler_ok = channel.HandleResponseData(handler);
  return trip;
}

// Wait until the server has created the listening instance for connection `c`
// so the client's Connect() cannot race CreateFile (a too-early CreateFile
// would fall back to the channel's own 2 s reconnect retry, which is
// unnecessary for these tests and nondeterministic in timing).
void WaitForReady(const std::vector<std::future<void> >& ready, size_t c) {
  if (c < ready.size())
    ready[c].wait();
}

}  // namespace

// ---------------------------------------------------------------------------
// Receive-path loopback tests (task items 1-2): real pipe, production
// _Receive() + HandleResponseData(), exact framing assertions.
// ---------------------------------------------------------------------------

// Case 1: a response with a non-empty body reaches the parser intact.
void loopback_receive_nonempty_body() {
  const std::wstring name(UniquePipeName(L"recv-body"));
  const std::wstring body = MakeValidBody(L"hello");
  std::vector<std::vector<PipeConnSpec> > connections(1);
  connections[0].push_back(PipeConnSpec());
  connections[0][0].response = MakeResponse(1, body);
  std::vector<std::vector<PipeConnResult> > results;
  std::vector<std::promise<void> > ready(1);
  std::vector<std::future<void> > ready_fut;
  ready_fut.push_back(ready[0].get_future());
  std::thread server([&] {
    results = RunLoopbackServer(name, connections, 65536, 128 * 1024, &ready);
  });

  WaitForReady(ready_fut, 0);
  weasel::PipeChannel<weasel::PipeMessage> channel{std::wstring(name)};
  channel.Connect();
  weasel::PipeMessage req{WEASEL_IPC_ECHO, 0, 0};
  LoopbackRoundTrip trip = DoRoundTrip(channel, req);
  channel.Disconnect();
  server.join();

  BOOST_TEST(trip.transact_ok);
  BOOST_TEST(trip.handler_ok);
  BOOST_TEST_EQ(trip.result, (DWORD)1);
  BOOST_TEST(trip.cap.parsed);
  BOOST_TEST(trip.cap.length == body.size());
  BOOST_TEST(trip.cap.text == body);
}

// Cases 2-3: after a non-empty body, a header-only response must hand the
// handler zero body characters (no stale bytes from the first response).
void loopback_receive_header_only_after_body() {
  const std::wstring name(UniquePipeName(L"recv-header-only"));
  const std::wstring body1 = MakeValidBody(L"first");
  std::vector<std::vector<PipeConnSpec> > connections(1);
  connections[0].push_back(PipeConnSpec());
  connections[0][0].response = MakeResponse(2, body1);
  connections[0][0].close_after_write = false;  // continue on this connection
  connections[0].push_back(PipeConnSpec());
  connections[0][1].response = MakeResponse(3, std::wstring());  // 4-byte DWORD
  std::vector<std::vector<PipeConnResult> > results;
  std::vector<std::promise<void> > ready(1);
  std::vector<std::future<void> > ready_fut;
  ready_fut.push_back(ready[0].get_future());
  std::thread server([&] {
    results = RunLoopbackServer(name, connections, 65536, 128 * 1024, &ready);
  });

  WaitForReady(ready_fut, 0);
  weasel::PipeChannel<weasel::PipeMessage> channel{std::wstring(name)};
  channel.Connect();
  weasel::PipeMessage req{WEASEL_IPC_ECHO, 0, 0};
  LoopbackRoundTrip trip1 = DoRoundTrip(channel, req);
  LoopbackRoundTrip trip2 = DoRoundTrip(channel, req);
  channel.Disconnect();
  server.join();

  BOOST_TEST(trip1.transact_ok);
  BOOST_TEST(trip1.handler_ok);
  BOOST_TEST_EQ(trip1.result, (DWORD)2);
  BOOST_TEST(trip1.cap.parsed);
  BOOST_TEST(trip1.cap.length == body1.size());
  BOOST_TEST(trip1.cap.text == body1);
  BOOST_TEST(trip2.transact_ok);
  BOOST_TEST_EQ(trip2.result, (DWORD)3);
  // The second handler must see zero body characters -- never the first body.
  BOOST_TEST_EQ(trip2.cap.length, (UINT)0);
  BOOST_TEST(trip2.cap.text.empty());
}

// Cases 4-5: a body longer than the 4-byte initial read (ERROR_MORE_DATA) must
// be accumulated completely and the parser must get the exact byte count.
void loopback_receive_more_data_exact_length() {
  const std::wstring name(UniquePipeName(L"recv-more-data"));
  const std::wstring body = MakeValidBody(L"hello-more-data");
  BOOST_ASSERT(body.size() * sizeof(wchar_t) > sizeof(DWORD));  // really > 4
  std::vector<std::vector<PipeConnSpec> > connections(1);
  connections[0].push_back(PipeConnSpec());
  connections[0][0].response = MakeResponse(4, body);
  std::vector<std::vector<PipeConnResult> > results;
  std::vector<std::promise<void> > ready(1);
  std::vector<std::future<void> > ready_fut;
  ready_fut.push_back(ready[0].get_future());
  std::thread server([&] {
    results = RunLoopbackServer(name, connections, 65536, 128 * 1024, &ready);
  });

  WaitForReady(ready_fut, 0);
  weasel::PipeChannel<weasel::PipeMessage> channel{std::wstring(name)};
  channel.Connect();
  weasel::PipeMessage req{WEASEL_IPC_ECHO, 0, 0};
  LoopbackRoundTrip trip = DoRoundTrip(channel, req);
  channel.Disconnect();
  server.join();

  BOOST_TEST(trip.transact_ok);
  BOOST_TEST(trip.handler_ok);
  BOOST_TEST_EQ(trip.result, (DWORD)4);
  BOOST_TEST(trip.cap.parsed);
  // The exact body length, in characters, must reach the parser.
  BOOST_TEST(trip.cap.length == body.size());
  BOOST_TEST(trip.cap.text == body);
}

// Case 6: a response at the maximum supported message size (4 + 65532 body
// bytes = 65536 total) must be received completely.
void loopback_receive_max_message() {
  const std::wstring name(UniquePipeName(L"recv-max"));
  // body = protocol.version line + action line + commit line + terminator,
  // padded so the body is exactly the channel's maximum (32766 wchar).
  std::wstring body = L"protocol.version=1\naction=commit\ncommit=";
  BOOST_ASSERT(body.size() + 3 <= kLpClientMaxBodyWchar);
  body.append(kLpClientMaxBodyWchar - body.size() - 3, L'a');
  body += L"\n.\n";
  BOOST_ASSERT(body.size() == kLpClientMaxBodyWchar);
  std::vector<std::vector<PipeConnSpec> > connections(1);
  connections[0].push_back(PipeConnSpec());
  connections[0][0].response = MakeResponse(5, body);
  std::vector<std::vector<PipeConnResult> > results;
  std::vector<std::promise<void> > ready(1);
  std::vector<std::future<void> > ready_fut;
  ready_fut.push_back(ready[0].get_future());
  std::thread server([&] {
    results = RunLoopbackServer(name, connections, 65536, 128 * 1024, &ready);
  });

  WaitForReady(ready_fut, 0);
  weasel::PipeChannel<weasel::PipeMessage> channel{std::wstring(name)};
  channel.Connect();
  weasel::PipeMessage req{WEASEL_IPC_ECHO, 0, 0};
  LoopbackRoundTrip trip = DoRoundTrip(channel, req);
  channel.Disconnect();
  server.join();

  BOOST_TEST(trip.transact_ok);
  BOOST_TEST(trip.handler_ok);
  BOOST_TEST_EQ(trip.result, (DWORD)5);
  BOOST_TEST(trip.cap.parsed);
  BOOST_TEST(trip.cap.length == kLpClientMaxBodyWchar);
  BOOST_TEST(trip.cap.text == body);
}

// Case 7: a response exceeding the supported size (4 + 65534 bytes) must be
// rejected as a framing failure -- never handed to the parser.
void loopback_receive_oversize() {
  const std::wstring name(UniquePipeName(L"recv-oversize"));
  std::wstring body = L"protocol.version=1\naction=commit\ncommit=";
  BOOST_ASSERT(body.size() + 3 <= kLpClientMaxBodyWchar + 1);
  body.append(kLpClientMaxBodyWchar + 1 - body.size() - 3, L'a');
  body += L"\n.\n";
  BOOST_ASSERT(body.size() == kLpClientMaxBodyWchar + 1);
  std::vector<std::vector<PipeConnSpec> > connections(1);
  connections[0].push_back(PipeConnSpec());
  connections[0][0].response = MakeResponse(6, body);  // 4 + 65534 = 65538
  std::vector<std::vector<PipeConnResult> > results;
  std::vector<std::promise<void> > ready(1);
  std::vector<std::future<void> > ready_fut;
  ready_fut.push_back(ready[0].get_future());
  std::thread server([&] {
    results = RunLoopbackServer(name, connections, 65536, 128 * 1024, &ready);
  });

  WaitForReady(ready_fut, 0);
  weasel::PipeChannel<weasel::PipeMessage> channel{std::wstring(name)};
  channel.Connect();
  weasel::PipeMessage req{WEASEL_IPC_ECHO, 0, 0};
  const std::uint64_t before =
      weasel::IpcFaultTotal(weasel::IpcFaultCategory::ProtocolError);
  bool threw = false;
  try {
    channel.Transact(req);
  } catch (...) {
    threw = true;
  }
  channel.Disconnect();
  server.join();

  BOOST_TEST(threw);
  BOOST_TEST(weasel::IpcFaultTotal(weasel::IpcFaultCategory::ProtocolError) >=
             before + 1);
}

// Case 8: a malformed/incomplete body (no "." terminator) is passed to the
// parser, which must reject it; the framing length is still exact.
void loopback_receive_malformed_no_terminator() {
  const std::wstring name(UniquePipeName(L"recv-malformed"));
  std::wstring body = L"protocol.version=1\naction=commit\ncommit=hello\n";
  std::vector<std::vector<PipeConnSpec> > connections(1);
  connections[0].push_back(PipeConnSpec());
  connections[0][0].response = MakeResponse(7, body);
  std::vector<std::vector<PipeConnResult> > results;
  std::vector<std::promise<void> > ready(1);
  std::vector<std::future<void> > ready_fut;
  ready_fut.push_back(ready[0].get_future());
  std::thread server([&] {
    results = RunLoopbackServer(name, connections, 65536, 128 * 1024, &ready);
  });

  WaitForReady(ready_fut, 0);
  weasel::PipeChannel<weasel::PipeMessage> channel{std::wstring(name)};
  channel.Connect();
  weasel::PipeMessage req{WEASEL_IPC_ECHO, 0, 0};
  LoopbackRoundTrip trip = DoRoundTrip(channel, req);
  channel.Disconnect();
  server.join();

  BOOST_TEST(trip.transact_ok);
  BOOST_TEST_EQ(trip.result, (DWORD)7);
  // The receive framed the body exactly, but the parser rejects it.
  BOOST_TEST(trip.cap.length == body.size());
  BOOST_TEST(!trip.cap.parsed);
  BOOST_TEST(!trip.handler_ok);
}

// Case 9: a failed receive must not expose data from the previous response.
void loopback_receive_failed_receive_keeps_no_stale_data() {
  const std::wstring name(UniquePipeName(L"recv-fail-stale"));
  const std::wstring body1 = MakeValidBody(L"stale-me");
  std::vector<std::vector<PipeConnSpec> > connections(1);
  connections[0].push_back(PipeConnSpec());
  connections[0][0].response = MakeResponse(8, body1);
  connections[0][0].close_after_write = false;  // continue on this connection
  connections[0].push_back(PipeConnSpec());
  connections[0][1].write_response = false;  // accept, read, then disconnect
  std::vector<std::vector<PipeConnResult> > results;
  std::vector<std::promise<void> > ready(1);
  std::vector<std::future<void> > ready_fut;
  ready_fut.push_back(ready[0].get_future());
  std::thread server([&] {
    results = RunLoopbackServer(name, connections, 65536, 128 * 1024, &ready);
  });

  WaitForReady(ready_fut, 0);
  weasel::PipeChannel<weasel::PipeMessage> channel{std::wstring(name)};
  channel.Connect();
  weasel::PipeMessage req{WEASEL_IPC_ECHO, 0, 0};
  LoopbackRoundTrip trip1 = DoRoundTrip(channel, req);

  bool threw2 = false;
  try {
    channel.Transact(req);  // server disconnects without a response
  } catch (...) {
    threw2 = true;
  }
  // The next handler call must see zero bytes, never the first body.
  LoopbackCapture cap2;
  std::function<bool(LPWSTR, UINT)> handler2 = [&](LPWSTR buf,
                                                   UINT len) -> bool {
    cap2.length = len;
    cap2.text.assign(buf, len);
    return true;
  };
  channel.HandleResponseData(handler2);
  channel.Disconnect();
  server.join();

  BOOST_TEST(trip1.transact_ok);
  BOOST_TEST_EQ(trip1.result, (DWORD)8);
  BOOST_TEST(trip1.cap.parsed);
  BOOST_TEST(trip1.cap.length == body1.size());
  BOOST_TEST(threw2);
  BOOST_TEST_EQ(cap2.length, (UINT)0);
  BOOST_TEST(cap2.text.empty());
}

// Case 10: after a failed receive, a subsequent valid response still works
// (the channel must reconnect instead of reusing a desynchronized stream).
void loopback_receive_recovers_after_failed_receive() {
  const std::wstring name(UniquePipeName(L"recv-recover"));
  const std::wstring body1 = MakeValidBody(L"before");
  const std::wstring body2 = MakeValidBody(L"after");
  // Connection 1: valid response, then an oversized response that HOLDS the
  // pipe open. The client must drop its handle (stream desynchronized: 2
  // unread bytes) and reconnect.
  std::vector<std::vector<PipeConnSpec> > connections(2);
  connections[0].push_back(PipeConnSpec());
  connections[0][0].response = MakeResponse(9, body1);
  connections[0][0].close_after_write = false;  // continue on this connection
  connections[0].push_back(PipeConnSpec());
  {
    std::wstring over = L"protocol.version=1\naction=commit\ncommit=";
    over.append(kLpClientMaxBodyWchar + 1 - over.size() - 3, L'b');
    over += L"\n.\n";
    connections[0][1].response = MakeResponse(10, over);
    connections[0][1].close_after_write = false;  // last spec: hold open
  }
  // Connection 2: valid response.
  connections[1].push_back(PipeConnSpec());
  connections[1][0].response = MakeResponse(11, body2);
  std::vector<std::vector<PipeConnResult> > results;
  std::vector<std::promise<void> > ready(2);
  std::vector<std::future<void> > ready_fut;
  for (int i = 0; i < 2; ++i)
    ready_fut.push_back(ready[i].get_future());
  std::thread server([&] {
    results = RunLoopbackServer(name, connections, 65536, 128 * 1024, &ready);
  });

  WaitForReady(ready_fut, 0);
  weasel::PipeChannel<weasel::PipeMessage> channel{std::wstring(name)};
  channel.Connect();
  weasel::PipeMessage req{WEASEL_IPC_ECHO, 0, 0};
  LoopbackRoundTrip trip1 = DoRoundTrip(channel, req);

  bool threw2 = false;
  try {
    channel.Transact(req);  // oversized response -> framing failure
  } catch (...) {
    threw2 = true;
  }
  WaitForReady(ready_fut, 1);  // connection 2 is listening
  // Must reconnect (connection 2) and succeed.
  LoopbackRoundTrip trip3 = DoRoundTrip(channel, req);
  channel.Disconnect();
  server.join();

  BOOST_TEST(trip1.transact_ok);
  BOOST_TEST_EQ(trip1.result, (DWORD)9);
  BOOST_TEST(trip1.cap.parsed);
  BOOST_TEST(threw2);
  BOOST_TEST(trip3.transact_ok);
  BOOST_TEST(trip3.handler_ok);
  BOOST_TEST_EQ(trip3.result, (DWORD)11);
  BOOST_TEST(trip3.cap.parsed);
  BOOST_TEST(trip3.cap.length == body2.size());
  BOOST_TEST(trip3.cap.text == body2);
}

// ---------------------------------------------------------------------------
// Outbound-boundary loopback tests (task item 3): the production _Send()
// over a real pipe. The server asserts the request bytes that actually
// arrived, so rejection-before-transmission is provable.
// ---------------------------------------------------------------------------

// B1: a request body of exactly _SendBufferSizeW() wchar values (the maximum
// valid message, 12 + 65524 = 65536 bytes) is transmitted intact.
void loopback_send_max_valid() {
  const std::wstring name(UniquePipeName(L"send-max"));
  const size_t max_body_w =
      (64 * 1024 - sizeof(weasel::PipeMessage)) / sizeof(wchar_t);  // 32762
  const std::wstring body(max_body_w, L'x');
  std::vector<std::vector<PipeConnSpec> > connections(1);
  connections[0].push_back(PipeConnSpec());
  connections[0][0].response = MakeResponse(20, std::wstring());
  std::vector<std::vector<PipeConnResult> > results;
  std::vector<std::promise<void> > ready(1);
  std::vector<std::future<void> > ready_fut;
  ready_fut.push_back(ready[0].get_future());
  std::thread server([&] {
    results = RunLoopbackServer(name, connections, 65536, 128 * 1024, &ready);
  });

  WaitForReady(ready_fut, 0);
  weasel::PipeChannel<weasel::PipeMessage> channel{std::wstring(name)};
  channel.Connect();
  channel << body;
  weasel::PipeMessage req{WEASEL_IPC_ECHO, 0, 0};
  LoopbackRoundTrip trip = DoRoundTrip(channel, req);
  channel.Disconnect();
  server.join();

  BOOST_TEST(trip.transact_ok);
  BOOST_TEST_EQ(trip.result, (DWORD)20);
  BOOST_TEST(results[0][0].read_ok);
  BOOST_TEST(results[0][0].request_bytes == 65536);
}

// B2: a body one wchar above the maximum is rejected before any byte is
// transmitted; the server sees an empty request.
void loopback_send_oversize_rejected_before_write() {
  const std::wstring name(UniquePipeName(L"send-oversize"));
  const size_t over_w =
      (64 * 1024 - sizeof(weasel::PipeMessage)) / sizeof(wchar_t) + 1;  // 32763
  const std::wstring body(over_w, L'y');
  std::vector<std::vector<PipeConnSpec> > connections(1);
  connections[0].push_back(PipeConnSpec());
  std::vector<std::vector<PipeConnResult> > results;
  std::vector<std::promise<void> > ready(1);
  std::vector<std::future<void> > ready_fut;
  ready_fut.push_back(ready[0].get_future());
  std::thread server([&] {
    results = RunLoopbackServer(name, connections, 65536, 128 * 1024, &ready);
  });

  WaitForReady(ready_fut, 0);
  weasel::PipeChannel<weasel::PipeMessage> channel{std::wstring(name)};
  channel.Connect();
  channel << body;
  weasel::PipeMessage req{WEASEL_IPC_ECHO, 0, 0};
  const std::uint64_t before =
      weasel::IpcFaultTotal(weasel::IpcFaultCategory::ProtocolError);
  bool threw = false;
  try {
    channel.Transact(req);
  } catch (...) {
    threw = true;
  }
  channel.Disconnect();  // unblock the server's request read
  server.join();

  BOOST_TEST(threw);
  BOOST_TEST(weasel::IpcFaultTotal(weasel::IpcFaultCategory::ProtocolError) >=
             before + 1);
  // The server read nothing: the oversized message never hit the wire.
  BOOST_TEST(!results[0][0].read_ok);
  BOOST_TEST_EQ(results[0][0].request_bytes, (DWORD)0);
}

// B3: a much larger body (stream overflow) takes the same reject path.
void loopback_send_stream_overflow_rejected() {
  const std::wstring name(UniquePipeName(L"send-overflow"));
  const std::wstring body(40000, L'z');  // > 64 KiB / 2 bytes
  std::vector<std::vector<PipeConnSpec> > connections(1);
  connections[0].push_back(PipeConnSpec());
  std::vector<std::vector<PipeConnResult> > results;
  std::vector<std::promise<void> > ready(1);
  std::vector<std::future<void> > ready_fut;
  ready_fut.push_back(ready[0].get_future());
  std::thread server([&] {
    results = RunLoopbackServer(name, connections, 65536, 128 * 1024, &ready);
  });

  WaitForReady(ready_fut, 0);
  weasel::PipeChannel<weasel::PipeMessage> channel{std::wstring(name)};
  channel.Connect();
  channel << body;
  weasel::PipeMessage req{WEASEL_IPC_ECHO, 0, 0};
  const std::uint64_t before =
      weasel::IpcFaultTotal(weasel::IpcFaultCategory::ProtocolError);
  bool threw = false;
  try {
    channel.Transact(req);
  } catch (...) {
    threw = true;
  }
  channel.Disconnect();
  server.join();

  BOOST_TEST(threw);
  BOOST_TEST(weasel::IpcFaultTotal(weasel::IpcFaultCategory::ProtocolError) >=
             before + 1);
  BOOST_TEST(!results[0][0].read_ok);
  BOOST_TEST_EQ(results[0][0].request_bytes, (DWORD)0);
}

// B4: a write that fails (the server breaks the connection) must fail loudly
// -- never a silent success. The no-server test
// (pipe_send_failure_is_reported_twice) asserts the exact fault floor; this
// loopback test proves a real, previously-good connection also fails loudly.
// Two-phase synchronization makes the failure deterministic: the server only
// disconnects after the client has finished Connect() (so
// SetNamedPipeHandleState cannot race the disconnect), and the client only
// writes after the server has finished disconnecting (so the cached handle is
// known-stale).
void loopback_send_failed_write() {
  const std::wstring name(UniquePipeName(L"send-fail"));
  std::promise<void> server_ready;
  std::future<void> server_ready_fut = server_ready.get_future();
  std::promise<void> client_connected;
  std::future<void> client_fut = client_connected.get_future();
  std::promise<void> server_disconnected;
  std::future<void> server_fut = server_disconnected.get_future();
  std::thread server([&] {
    HANDLE pipe = CreateNamedPipeW(
        name.c_str(), PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
        PIPE_UNLIMITED_INSTANCES, 128 * 1024, 128 * 1024, 0, nullptr);
    server_ready.set_value();  // the instance now exists
    if (pipe == INVALID_HANDLE_VALUE) {
      client_fut.wait();
      server_disconnected.set_value();
      return;
    }
    if (!ConnectNamedPipe(pipe, nullptr) &&
        GetLastError() != ERROR_PIPE_CONNECTED) {
      CloseHandle(pipe);
      client_fut.wait();
      server_disconnected.set_value();
      return;
    }
    // The client has opened the handle. Wait until its Connect() has finished
    // (SetNamedPipeHandleState done), then break the connection.
    client_fut.wait();
    DisconnectNamedPipe(pipe);
    CloseHandle(pipe);
    server_disconnected.set_value();
  });

  server_ready_fut.wait();  // the instance exists before the client connects
  weasel::PipeChannel<weasel::PipeMessage> channel{std::wstring(name)};
  BOOST_TEST(channel.Connect());
  client_connected.set_value();
  server_fut.wait();  // the server has disconnected the pipe

  const std::uint64_t before =
      weasel::IpcFaultTotal(weasel::IpcFaultCategory::PipeError);
  channel << L"action=session\n";
  weasel::PipeMessage req{WEASEL_IPC_ECHO, 0, 0};
  bool threw = false;
  try {
    channel.Transact(req);
  } catch (...) {
    threw = true;
  }
  channel.Disconnect();
  server.join();

  BOOST_TEST(threw);
  BOOST_TEST(weasel::IpcFaultTotal(weasel::IpcFaultCategory::PipeError) >=
             before + 2);
}

// B5: after an oversized-message rejection, a valid message succeeds -- and
// the server proves the oversized message transmitted no bytes.
void loopback_send_valid_after_oversize_rejection() {
  const std::wstring name(UniquePipeName(L"send-after-oversize"));
  // Connection 1: the client attempts an oversized request and rejects it; the
  // server must read nothing on this connection.
  std::vector<std::vector<PipeConnSpec> > connections(2);
  connections[0].push_back(PipeConnSpec());
  connections[0][0].write_response = false;
  // Connection 2: a valid request arrives and gets a response.
  connections[1].push_back(PipeConnSpec());
  connections[1][0].response = MakeResponse(21, MakeValidBody(L"ok"));
  std::vector<std::vector<PipeConnResult> > results;
  std::vector<std::promise<void> > ready(2);
  std::vector<std::future<void> > ready_fut;
  for (int i = 0; i < 2; ++i)
    ready_fut.push_back(ready[i].get_future());
  std::thread server([&] {
    results = RunLoopbackServer(name, connections, 65536, 128 * 1024, &ready);
  });

  WaitForReady(ready_fut, 0);
  weasel::PipeChannel<weasel::PipeMessage> channel{std::wstring(name)};
  channel.Connect();
  channel << std::wstring(40000, L'w');  // oversized
  weasel::PipeMessage req{WEASEL_IPC_ECHO, 0, 0};
  bool threw = false;
  try {
    channel.Transact(req);
  } catch (...) {
    threw = true;
  }
  channel.Disconnect();  // unblock connection 1; reconnection happens below

  WaitForReady(ready_fut, 1);
  channel.ClearBufferStream();
  channel << L"action=session\n";
  LoopbackRoundTrip trip = DoRoundTrip(channel, req);
  channel.Disconnect();
  server.join();

  BOOST_TEST(threw);
  BOOST_TEST(trip.transact_ok);
  BOOST_TEST_EQ(trip.result, (DWORD)21);
  // Connection 1 saw zero bytes: the oversized message was rejected before any
  // part of it was transmitted.
  BOOST_TEST(!results[0][0].read_ok);
  BOOST_TEST_EQ(results[0][0].request_bytes, (DWORD)0);
  // Connection 2 received exactly the valid request: 12-byte header + 16-char
  // "action=session\n" body.
  BOOST_TEST(results[1][0].read_ok);
  // Connection 2 received exactly the valid request: 12-byte header + 15-char
  // "action=session\n" body.
  BOOST_TEST(results[1][0].request_bytes == 12 + 15 * sizeof(wchar_t));
}

void run_loopback_pipe_tests() {
  loopback_receive_nonempty_body();
  loopback_receive_header_only_after_body();
  loopback_receive_more_data_exact_length();
  loopback_receive_max_message();
  loopback_receive_oversize();
  loopback_receive_malformed_no_terminator();
  loopback_receive_failed_receive_keeps_no_stale_data();
  loopback_receive_recovers_after_failed_receive();
  loopback_send_max_valid();
  loopback_send_oversize_rejected_before_write();
  loopback_send_stream_overflow_rejected();
  loopback_send_failed_write();
  loopback_send_valid_after_oversize_rejection();
}
#endif  // _WIN32

// ---- unified fault reporting ----
// The reporter must count every fault, rate-limit only the output lines,
// classify bad_alloc separately, and never throw -- including on null inputs
// and under concurrent reporting.

void fault_reporter_records_and_never_throws() {
  const std::uint64_t before =
      weasel::IpcFaultTotal(weasel::IpcFaultCategory::UnexpectedException);
  // Null site and null reason must be tolerated.
  weasel::ReportIpcFault(weasel::IpcFaultCategory::UnexpectedException, nullptr,
                         nullptr);
  weasel::ReportIpcFault(weasel::IpcFaultCategory::UnexpectedException,
                         "fault_reporter_records_and_never_throws",
                         "synthetic fault");
  BOOST_TEST(weasel::IpcFaultTotal(
                 weasel::IpcFaultCategory::UnexpectedException) == before + 2);
}

void fault_reporter_rate_limits_lines_not_counts() {
  const std::uint64_t before =
      weasel::IpcFaultTotal(weasel::IpcFaultCategory::UnexpectedException);
  for (int i = 0; i < 50; ++i) {
    weasel::ReportIpcFault(weasel::IpcFaultCategory::UnexpectedException,
                           "fault_reporter_rate_limits_lines_not_counts",
                           "burst");
  }
  // Every occurrence is counted...
  BOOST_TEST(weasel::IpcFaultTotal(
                 weasel::IpcFaultCategory::UnexpectedException) == before + 50);
  // ...while the debug output is capped by the rate limiter (first
  // kIpcFaultFirstLogged lines, then one per window). Nothing to assert on
  // the ODS side here; the counter split is observable in a debugger.
}

void try_deserialize_reports_to_fault_counters() {
  const std::uint64_t before =
      weasel::IpcFaultTotal(weasel::IpcFaultCategory::DeserializeError);
  weasel::CandidateInfo target;
  std::wstringstream ss(L"not a serialized CandidateInfo");
  boost::archive::text_wiarchive ia(ss, boost::archive::no_header);
  BOOST_TEST(!weasel::TryDeserialize(ia, target));
  BOOST_TEST(weasel::IpcFaultTotal(
                 weasel::IpcFaultCategory::DeserializeError) == before + 1);
}

void handler_exception_reaches_fault_counters() {
  const std::uint64_t before =
      weasel::IpcFaultTotal(weasel::IpcFaultCategory::HandlerException);
  weasel::PipeChannel<DWORD> channel(
      std::wstring(L"\\\\.\\pipe\\weasel-fault-reporter-unused"));
  bool result = channel.HandleResponseData(
      [](LPWSTR, UINT) -> bool { throw std::runtime_error("handler fault"); });
  BOOST_TEST(!result);
  BOOST_TEST(weasel::IpcFaultTotal(
                 weasel::IpcFaultCategory::HandlerException) == before + 1);
}

void fault_reporter_is_thread_safe() {
  // Several TSF threads can report at the same time; the totals must come
  // out exact, not racy.
  const std::uint64_t before =
      weasel::IpcFaultTotal(weasel::IpcFaultCategory::ResourceExhaustion);
  constexpr int kThreads = 4;
  constexpr int kPerThread = 250;
  {
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([kPerThread] {
        for (int i = 0; i < kPerThread; ++i) {
          weasel::ReportIpcFault(weasel::IpcFaultCategory::ResourceExhaustion,
                                 "fault_reporter_is_thread_safe", "burst");
        }
      });
    }
    for (auto& th : threads)
      th.join();
  }
  BOOST_TEST(
      weasel::IpcFaultTotal(weasel::IpcFaultCategory::ResourceExhaustion) ==
      before + kThreads * kPerThread);
}

int _tmain(int argc, _TCHAR* argv[]) {
  // Selector for validating the handshake subset alone, independent of the
  // other response-parser cases:  TestResponseParser.exe /handshake
  const bool handshake_only = (argc > 1 && !wcscmp(argv[1], L"/handshake"));

  if (handshake_only) {
    protocol_version_line_is_parsed();
    protocol_version_reported_verbatim();
    absent_protocol_version_is_minus_one();
    malformed_protocol_version_is_invalid();
    non_decimal_protocol_version_is_absent();
    out_of_range_protocol_version_is_absent();
    handshake_line_does_not_disturb_action_parsing();
    truncated_response_keeps_protocol_version();
    truncation_before_version_line_is_distinguished();
    repeated_responses_classify_independently();
    unsupported_version_refuses_the_payload();
    matching_version_parses_the_payload();
    malformed_version_refuses_the_payload();
    empty_version_value_is_invalid_and_refuses_the_payload();
    truncated_stream_before_header_is_reported();
    version_line_after_action_header_still_gates();
    duplicate_version_unsupported_then_valid_refuses_payload();
    duplicate_version_valid_then_unsupported_refuses_payload();
    duplicate_identical_versions_refuse_payload();
    duplicate_version_malformed_then_valid_refuses_payload();
    feed_rejects_duplicate_protocol_version();
  } else {
    test_1();
    test_2();
    test_3();
    test_4();
    protocol_version_line_is_parsed();
    protocol_version_reported_verbatim();
    absent_protocol_version_is_minus_one();
    malformed_protocol_version_is_invalid();
    non_decimal_protocol_version_is_absent();
    out_of_range_protocol_version_is_absent();
    handshake_line_does_not_disturb_action_parsing();
    truncated_response_keeps_protocol_version();
    truncation_before_version_line_is_distinguished();
    repeated_responses_classify_independently();
    unsupported_version_refuses_the_payload();
    matching_version_parses_the_payload();
    malformed_version_refuses_the_payload();
    empty_version_value_is_invalid_and_refuses_the_payload();
    truncated_stream_before_header_is_reported();
    version_line_after_action_header_still_gates();
    duplicate_version_unsupported_then_valid_refuses_payload();
    duplicate_version_valid_then_unsupported_refuses_payload();
    duplicate_identical_versions_refuse_payload();
    duplicate_version_malformed_then_valid_refuses_payload();
    feed_rejects_duplicate_protocol_version();
    try_deserialize_reports_failure_without_transaction();
    malformed_ctx_cand_keeps_previous_cinfo();
    malformed_style_keeps_previous_values();
    transactional_store_publishes_valid_archive();
    pipe_channel_swallows_handler_exception();
    pipe_channel_handler_recovers_after_exception();
    pipe_send_failure_is_reported_twice();
    truncated_candidate_transaction_commits_nothing();
    full_response_with_valid_candidate_reports_success();
    truncated_candidate_fails_the_whole_response();
    garbage_candidate_fails_the_whole_response();
    full_response_with_valid_style_reports_success();
    truncated_style_fails_the_whole_response_and_keeps_previous_style();
    failed_line_stops_processing_and_keeps_valid_prefix();
    parser_processes_next_valid_response_after_failure();
    channel_receive_length_limits_handler_window();
    oversized_send_is_rejected_and_reported();
    fault_reporter_records_and_never_throws();
    fault_reporter_rate_limits_lines_not_counts();
    try_deserialize_reports_to_fault_counters();
    handler_exception_reaches_fault_counters();
    fault_reporter_is_thread_safe();
#ifdef _WIN32
    run_loopback_pipe_tests();
#endif
  }

  system("pause");
  return boost::report_errors();
}
