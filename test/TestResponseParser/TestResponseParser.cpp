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
  }

  system("pause");
  return boost::report_errors();
}
