// TestResponseParser.cpp : Defines the entry point for the console application.
//

#include "stdafx.h"
#include <boost/detail/lightweight_test.hpp>
#include <ResponseParser.h>
#include <string>

// P2 regression tests: malformed IPC payloads must not throw across the
// TSF callback boundary, and must not publish a half-deserialized object.
#include <sstream>
#include <stdexcept>
#include <boost/archive/text_wiarchive.hpp>
#include <boost/archive/text_woarchive.hpp>
#include <PipeChannel.h>
#include "../../WeaselIPC/Deserializer.h"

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

// ---- response-level error propagation ----
// A deserialization failure must reach the response result. operator() is
// what DoEditSession sees as `ok`, so every case below asserts the parser's
// own return value: a swallowed exception must not surface as success.

// Helper: serialize a small CandidateInfo payload the same way the server
// does (boost text_woarchive).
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

int _tmain(int argc, _TCHAR* argv[]) {
  test_1();
  test_2();
  test_3();
  test_4();
  try_deserialize_reports_failure_without_transaction();
  malformed_ctx_cand_keeps_previous_cinfo();
  malformed_style_keeps_previous_values();
  transactional_store_publishes_valid_archive();
  pipe_channel_swallows_handler_exception();
  truncated_candidate_transaction_commits_nothing();
  full_response_with_valid_candidate_reports_success();
  truncated_candidate_fails_the_whole_response();
  garbage_candidate_fails_the_whole_response();
  full_response_with_valid_style_reports_success();
  truncated_style_fails_the_whole_response_and_keeps_previous_style();
  failed_line_stops_processing_and_keeps_valid_prefix();
  parser_processes_next_valid_response_after_failure();

  system("pause");
  return boost::report_errors();
}
