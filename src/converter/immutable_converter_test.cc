// Copyright 2010-2021, Google Inc.
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are
// met:
//
//     * Redistributions of source code must retain the above copyright
// notice, this list of conditions and the following disclaimer.
//     * Redistributions in binary form must reproduce the above
// copyright notice, this list of conditions and the following disclaimer
// in the documentation and/or other materials provided with the
// distribution.
//     * Neither the name of Google Inc. nor the names of its
// contributors may be used to endorse or promote products derived from
// this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
// OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
// LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
// DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
// THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

#include "converter/immutable_converter.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/strings/string_view.h"
#include "base/util.h"
#include "converter/attribute.h"
#include "converter/candidate.h"
#include "converter/inner_segment.h"
#include "converter/jasmine/jasmine_engine.h"
#include "converter/lattice.h"
#include "converter/node.h"
#include "converter/segments.h"
#include "converter/segments_matchers.h"
#include "data_manager/testing/mock_data_manager.h"
#include "dictionary/dictionary_interface.h"
#include "engine/modules.h"
#include "protocol/commands.pb.h"
#include "protocol/user_dictionary_storage.pb.h"
#include "request/conversion_request.h"
#include "request/options.h"
#include "request/request_test_util.h"
#include "testing/gmock.h"
#include "testing/gunit.h"
#include "testing/test_peer.h"

namespace mozc {

class ImmutableConverterTestPeer : testing::TestPeer<ImmutableConverter> {
 public:
  explicit ImmutableConverterTestPeer(ImmutableConverter& converter)
      : testing::TestPeer<ImmutableConverter>(converter) {}

  // Make them public via peer class.
  PEER_METHOD(MakeLattice);
  PEER_METHOD(Viterbi);
  PEER_METHOD(InsertDummyCandidates);
  PEER_METHOD(TryApplyJasmineForPrediction);
};

namespace {

using converter::Attribute;
using converter::Candidate;
using dictionary::DictionaryInterface;
using ::testing::StrEq;

void SetCandidate(std::string key, std::string value, Segment* segment) {
  segment->set_key(key);
  Candidate* candidate = segment->add_candidate();
  candidate->key = key;
  candidate->value = value;
  candidate->content_key = std::move(key);
  candidate->content_value = std::move(value);
}

int GetCandidateIndexByValue(absl::string_view value, const Segment& segment) {
  for (size_t i = 0; i < segment.candidates_size(); ++i) {
    if (segment.candidate(i).value == value) {
      return i;
    }
  }
  return -1;  // not found
}

class MockDataAndImmutableConverter {
 public:
  // Initializes data and immutable converter with the mock data manager.
  MockDataAndImmutableConverter() {
    modules_ =
        engine::Modules::Create(std::make_unique<testing::MockDataManager>())
            .value();
    immutable_converter_ = std::make_unique<ImmutableConverter>(*modules_);
    CHECK(immutable_converter_);
  }

  ImmutableConverter* GetConverter() { return immutable_converter_.get(); }
  engine::Modules* GetModules() { return modules_.get(); }
  ImmutableConverterTestPeer GetConverterTestPeer() {
    return ImmutableConverterTestPeer(*immutable_converter_);
  }

 private:
  std::unique_ptr<engine::Modules> modules_;
  std::unique_ptr<ImmutableConverter> immutable_converter_;
};

}  // namespace

TEST(ImmutableConverterTest, KeepKeyForPrediction) {
  std::unique_ptr<MockDataAndImmutableConverter> data_and_converter =
      std::make_unique<MockDataAndImmutableConverter>();
  Segments segments;
  const ConversionRequest request =
      ConversionRequestBuilder()
          .SetOptions({.request_type = ConversionRequest::PREDICTION,
                       .max_conversion_candidates_size = 10})
          .Build();
  Segment* segment = segments.add_segment();
  const std::string kRequestKey = "よろしくおねがいしま";
  segment->set_key(kRequestKey);
  EXPECT_TRUE(data_and_converter->GetConverter()->Convert(request.options(),
                                                          &segments));
  EXPECT_EQ(segments.segments_size(), 1);
  EXPECT_GT(segments.segment(0).candidates_size(), 0);
  EXPECT_EQ(segments.segment(0).key(), kRequestKey);
}

TEST(ImmutableConverterTest, ResegmentTest) {
  std::unique_ptr<MockDataAndImmutableConverter> data_and_converter =
      std::make_unique<MockDataAndImmutableConverter>();
  Segments segments;
  const ConversionRequest request =
      ConversionRequestBuilder()
          .SetOptions({.request_type = ConversionRequest::CONVERSION,
                       .max_conversion_candidates_size = 10})
          .Build();

  {
    segments.Clear();
    Segment* segment = segments.add_segment();
    const std::string kRequestKey = "1ねんせい";
    segment->set_key(kRequestKey);
    EXPECT_TRUE(data_and_converter->GetConverter()->Convert(request.options(),
                                                            &segments));
    EXPECT_EQ(segments.segments_size(), 2);
    EXPECT_EQ(segments.segment(0).candidate(0).value, "1");
    EXPECT_EQ(segments.segment(1).candidate(0).value, "年生");
  }

  {
    segments.Clear();
    Segment* segment = segments.add_segment();
    const std::string kRequestKey = "ちゅう2";
    segment->set_key(kRequestKey);
    EXPECT_TRUE(data_and_converter->GetConverter()->Convert(request.options(),
                                                            &segments));
    EXPECT_EQ(segments.segments_size(), 2);
    EXPECT_EQ(segments.segment(0).candidate(0).value, "中");
    EXPECT_EQ(segments.segment(1).candidate(0).value, "2");
  }
}

TEST(ImmutableConverterTest, DummyCandidatesCost) {
  std::unique_ptr<MockDataAndImmutableConverter> data_and_converter =
      std::make_unique<MockDataAndImmutableConverter>();
  Segment segment;
  SetCandidate("てすと", "test", &segment);
  data_and_converter->GetConverterTestPeer().InsertDummyCandidates(&segment,
                                                                   10);
  EXPECT_GE(segment.candidates_size(), 3);
  EXPECT_LT(segment.candidate(0).wcost, segment.candidate(1).wcost);
  EXPECT_LT(segment.candidate(0).wcost, segment.candidate(2).wcost);
}

TEST(ImmutableConverterTest, DummyCandidatesInnerSegmentBoundary) {
  std::unique_ptr<MockDataAndImmutableConverter> data_and_converter =
      std::make_unique<MockDataAndImmutableConverter>();
  Segment segment;
  SetCandidate("てすと", "test", &segment);
  Candidate* c = segment.mutable_candidate(0);
  c->inner_segment_boundary = converter::BuildInnerSegmentBoundary(
      {{3, 2, 3, 2}, {6, 2, 6, 2}}, c->key, c->value);
  EXPECT_EQ(c->inner_segment_boundary.size(), 2);

  data_and_converter->GetConverterTestPeer().InsertDummyCandidates(&segment,
                                                                   10);
  ASSERT_GE(segment.candidates_size(), 3);
  for (size_t i = 1; i < 3; ++i) {
    EXPECT_TRUE(segment.candidate(i).inner_segment_boundary.empty());
  }
}

namespace {
class KeyCheckDictionary : public DictionaryInterface {
 public:
  explicit KeyCheckDictionary(absl::string_view query)
      : target_query_(query), received_target_query_(false) {}
  ~KeyCheckDictionary() override = default;

  bool HasKey(absl::string_view key) const override { return false; }
  bool HasValue(absl::string_view value) const override { return false; }

  void LookupPredictive(absl::string_view key, const ConversionOptions& options,
                        Callback* callback) const override {
    if (key == target_query_) {
      received_target_query_ = true;
    }
  }

  void LookupPrefix(absl::string_view key, const ConversionOptions& options,
                    Callback* callback) const override {
    // No check
  }

  void LookupExact(absl::string_view key, const ConversionOptions& options,
                   Callback* callback) const override {
    // No check
  }

  void LookupReverse(absl::string_view str, const ConversionOptions& options,
                     Callback* callback) const override {
    // No check
  }

  bool received_target_query() const { return received_target_query_; }

  void clear_received_target_query() { received_target_query_ = false; }

 private:
  const std::string target_query_;
  mutable bool received_target_query_;
};
}  // namespace

TEST(ImmutableConverterTest, InnerSegmenBoundaryForPrediction) {
  std::unique_ptr<MockDataAndImmutableConverter> data_and_converter =
      std::make_unique<MockDataAndImmutableConverter>();
  Segments segments;
  Segment* segment = segments.add_segment();
  const std::string kRequestKey = "わたしのなまえはなかのです";
  segment->set_key(kRequestKey);
  const ConversionRequest request =
      ConversionRequestBuilder()
          .SetOptions({.request_type = ConversionRequest::PREDICTION,
                       .max_conversion_candidates_size = 1})
          .Build();
  EXPECT_TRUE(data_and_converter->GetConverter()->Convert(request.options(),
                                                          &segments));
  ASSERT_EQ(1, segments.segments_size());
  ASSERT_EQ(1, segments.segment(0).candidates_size());

  // Result will be, "私の|名前は|中ノです" with mock dictionary.
  const Candidate& cand = segments.segment(0).candidate(0);
  std::vector<absl::string_view> keys, values, content_keys, content_values;
  for (const auto& iter : cand.inner_segments()) {
    keys.push_back(iter.GetKey());
    values.push_back(iter.GetValue());
    content_keys.push_back(iter.GetContentKey());
    content_values.push_back(iter.GetContentValue());
  }
  ASSERT_EQ(keys.size(), 3);
  EXPECT_EQ(keys[0], "わたしの");
  EXPECT_EQ(keys[1], "なまえは");
  EXPECT_EQ(keys[2], "なかのです");

  ASSERT_EQ(values.size(), 3);
  EXPECT_EQ(values[0], "私の");
  EXPECT_EQ(values[1], "名前は");
  EXPECT_EQ(values[2], "中ノです");

  ASSERT_EQ(3, content_keys.size());
  EXPECT_EQ(content_keys[0], "わたし");
  EXPECT_EQ(content_keys[1], "なまえ");
  EXPECT_EQ(content_keys[2], "なかの");

  ASSERT_EQ(content_values.size(), 3);
  EXPECT_EQ(content_values[0], "私");
  EXPECT_EQ(content_values[1], "名前");
  EXPECT_EQ(content_values[2], "中ノ");
}

TEST(ImmutableConverterTest, NoInnerSegmenBoundaryForConversion) {
  std::unique_ptr<MockDataAndImmutableConverter> data_and_converter =
      std::make_unique<MockDataAndImmutableConverter>();
  Segments segments;
  Segment* segment = segments.add_segment();
  const std::string kRequestKey = "わたしのなまえはなかのです";
  segment->set_key(kRequestKey);
  const ConversionRequest request =
      ConversionRequestBuilder()
          .SetRequestType(ConversionRequest::CONVERSION)
          .Build();
  EXPECT_TRUE(data_and_converter->GetConverter()->Convert(request.options(),
                                                          &segments));
  EXPECT_LE(1, segments.segments_size());
  EXPECT_LT(0, segments.segment(0).candidates_size());
  for (size_t i = 0; i < segments.segment(0).candidates_size(); ++i) {
    const Candidate& cand = segments.segment(0).candidate(i);
    EXPECT_TRUE(cand.inner_segment_boundary.empty());
  }
}

TEST(ImmutableConverterTest, MakeLatticeKatakana) {
  std::unique_ptr<MockDataAndImmutableConverter> data_and_converter =
      std::make_unique<MockDataAndImmutableConverter>();
  ImmutableConverterTestPeer converter =
      data_and_converter->GetConverterTestPeer();

  Segments segments;

  Segment* segment = segments.add_segment();
  segment->set_segment_type(Segment::FREE);
  segment->set_key("カタカナです");

  Lattice lattice;
  lattice.SetKey("カタカナです");
  const ConversionRequest request;
  converter.MakeLattice(request.options(), &segments, &lattice);

  // If the first character of a node is `ALPHABET` or `KATAKANA`,
  // `AddCharacterTypeBasedNodes` should create a node of the character type.
  const Node* node = lattice.begin_nodes(0).back();
  EXPECT_EQ(node->key, "カタカナ");
  EXPECT_EQ(node->value, "カタカナ");
}

TEST(ImmutableConverterTest, NotConnectedTest) {
  std::unique_ptr<MockDataAndImmutableConverter> data_and_converter =
      std::make_unique<MockDataAndImmutableConverter>();
  ImmutableConverterTestPeer converter =
      data_and_converter->GetConverterTestPeer();

  Segments segments;

  Segment* segment = segments.add_segment();
  segment->set_segment_type(Segment::FIXED_BOUNDARY);
  segment->set_key("しょうめい");

  segment = segments.add_segment();
  segment->set_segment_type(Segment::FREE);
  segment->set_key("できる");

  Lattice lattice;
  lattice.SetKey("しょうめいできる");
  const ConversionRequest request;
  converter.MakeLattice(request.options(), &segments, &lattice);

  converter.Viterbi(request.options(), segments, &lattice);

  // Intentionally segmented position - 1
  const size_t pos = strlen("しょうめ");
  bool tested = false;
  for (const Node* rnode : lattice.begin_nodes(pos)) {
    if (Util::CharsLen(rnode->key) <= 1) {
      continue;
    }
    // If len(rnode->value) > 1, that node should cross over the boundary
    EXPECT_EQ(rnode->prev, nullptr);
    tested = true;
  }
  EXPECT_TRUE(tested);
}

TEST(ImmutableConverterTest, HistoryKeyLengthIsVeryLong) {
  // "あ..." (100 times)
  const std::string kA100 =
      "あああああああああああああああああああああああああ"
      "あああああああああああああああああああああああああ"
      "あああああああああああああああああああああああああ"
      "あああああああああああああああああああああああああ";

  // Set up history segments.
  Segments segments;
  for (int i = 0; i < 4; ++i) {
    Segment* segment = segments.add_segment();
    segment->set_key(kA100);
    segment->set_segment_type(Segment::HISTORY);
    Candidate* candidate = segment->add_candidate();
    candidate->key = kA100;
    candidate->value = kA100;
  }

  // Set up a conversion segment.
  Segment* segment = segments.add_segment();
  const std::string kRequestKey = "あ";
  segment->set_key(kRequestKey);

  // Verify that history segments are cleared due to its length limit and at
  // least one candidate is generated.
  std::unique_ptr<MockDataAndImmutableConverter> data_and_converter =
      std::make_unique<MockDataAndImmutableConverter>();
  const ConversionRequest request =
      ConversionRequestBuilder()
          .SetRequestType(ConversionRequest::CONVERSION)
          .Build();
  EXPECT_TRUE(data_and_converter->GetConverter()->Convert(request.options(),
                                                          &segments));
  EXPECT_EQ(segments.history_segments_size(), 0);
  ASSERT_EQ(segments.conversion_segments_size(), 1);
  EXPECT_GT(segments.segment(0).candidates_size(), 0);
  EXPECT_EQ(segments.segment(0).key(), kRequestKey);
}

namespace {
bool AutoPartialSuggestionTestHelper(const ConversionRequest& request) {
  std::unique_ptr<MockDataAndImmutableConverter> data_and_converter =
      std::make_unique<MockDataAndImmutableConverter>();
  Segments segments;
  ConversionRequest::Options options = request.options();
  options.request_type = ConversionRequest::PREDICTION;
  options.max_conversion_candidates_size = 10;
  const ConversionRequest conversion_request =
      ConversionRequestBuilder()
          .SetConversionRequest(request)
          .SetOptions(std::move(options))
          .Build();
  Segment* segment = segments.add_segment();
  const std::string kRequestKey = "わたしのなまえはなかのです";
  segment->set_key(kRequestKey);
  EXPECT_TRUE(data_and_converter->GetConverter()->Convert(
      conversion_request.options(), &segments));
  EXPECT_EQ(segments.conversion_segments_size(), 1);
  EXPECT_LT(0, segments.segment(0).candidates_size());
  bool includes_only_first = false;
  absl::string_view segment_key = segments.segment(0).key();
  for (size_t i = 0; i < segments.segment(0).candidates_size(); ++i) {
    const Candidate& cand = segments.segment(0).candidate(i);
    if (cand.key.size() < segment_key.size() &&
        segment_key.starts_with(cand.key)) {
      includes_only_first = true;
      break;
    }
  }
  return includes_only_first;
}
}  // namespace

TEST(ImmutableConverterTest, EnableAutoPartialSuggestion) {
  const ConversionRequest conversion_request =
      ConversionRequestBuilder()
          .SetOptions({.create_partial_candidates = true})
          .Build();
  EXPECT_TRUE(conversion_request.options().create_partial_candidates);
  EXPECT_TRUE(AutoPartialSuggestionTestHelper(conversion_request));
}

TEST(ImmutableConverterTest, DisableAutoPartialSuggestion) {
  const ConversionRequest conversion_request =
      ConversionRequestBuilder()
          .SetOptions({.create_partial_candidates = false})
          .Build();
  EXPECT_FALSE(AutoPartialSuggestionTestHelper(conversion_request));
}

TEST(ImmutableConverterTest, AutoPartialSuggestionDefault) {
  const ConversionRequest conversion_request;
  EXPECT_FALSE(AutoPartialSuggestionTestHelper(conversion_request));
}

TEST(ImmutableConverterTest, FirstInnerSegment) {
  commands::Request request;
  request_test_util::FillMobileRequest(&request);
  const ConversionRequest conversion_request =
      ConversionRequestBuilder()
          .SetRequest(request)
          .SetOptions({
              .request_type = ConversionRequest::PREDICTION,
              .max_conversion_candidates_size = 100,
              .create_partial_candidates = true,
          })
          .Build();

  auto data_and_converter = std::make_unique<MockDataAndImmutableConverter>();

  Segments segments;
  Segment* segment = segments.add_segment();
  segment->set_key("くるまでこうどうした");
  EXPECT_TRUE(data_and_converter->GetConverter()->Convert(
      conversion_request.options(), &segments));

  constexpr auto KeyIs = [](const auto& key) {
    return Field(&Candidate::key, StrEq(key));
  };

  EXPECT_THAT(*segment, ContainsCandidate(KeyIs("くるまでこうどうした")));
  EXPECT_THAT(*segment, ContainsCandidate(KeyIs("くるまで")));
  EXPECT_THAT(*segment, ContainsCandidate(KeyIs("くる")));
}

TEST(ImmutableConverterTest, FirstInnerSegmentFiltering) {
  commands::Request request;
  request_test_util::FillMobileRequest(&request);
  const ConversionRequest conversion_request =
      ConversionRequestBuilder()
          .SetRequest(request)
          .SetOptions({
              .request_type = ConversionRequest::PREDICTION,
              .max_conversion_candidates_size = 100,
              .create_partial_candidates = true,
          })
          .Build();

  auto data_and_converter = std::make_unique<MockDataAndImmutableConverter>();
  constexpr auto ValueIs = [](const auto& value) {
    return Field(&Candidate::value, StrEq(value));
  };

  {
    Segments segments;
    Segment* segment = segments.add_segment();
    segment->set_key("したとき");
    EXPECT_TRUE(data_and_converter->GetConverter()->Convert(
        conversion_request.options(), &segments));

    EXPECT_THAT(*segment, ContainsCandidate(ValueIs("した時")));
    // The same segment structure, but included by char coverage rule.
    EXPECT_THAT(*segment, ContainsCandidate(ValueIs("したとき")));
  }
  {
    Segments segments;
    Segment* segment = segments.add_segment();
    segment->set_key("のとき");
    EXPECT_TRUE(data_and_converter->GetConverter()->Convert(
        conversion_request.options(), &segments));

    EXPECT_THAT(*segment, ContainsCandidate(ValueIs("の時")));
    // The same segment structure, included by char coverage.
    EXPECT_THAT(*segment, ContainsCandidate(ValueIs("のとき")));
  }
  {
    Segments segments;
    Segment* segment = segments.add_segment();
    segment->set_key("かえる");
    EXPECT_TRUE(data_and_converter->GetConverter()->Convert(
        conversion_request.options(), &segments));

    EXPECT_THAT(*segment, ContainsCandidate(ValueIs("換える")));
    EXPECT_THAT(*segment, ContainsCandidate(ValueIs("代える")));
    EXPECT_THAT(*segment, ContainsCandidate(ValueIs("買える")));
    // Included by cost diff
    EXPECT_THAT(*segment, ContainsCandidate(ValueIs("飼える")));
  }
  {
    Segments segments;
    Segment* segment = segments.add_segment();
    segment->set_key("くるまでこうどうした");
    EXPECT_TRUE(data_and_converter->GetConverter()->Convert(
        conversion_request.options(), &segments));

    EXPECT_THAT(*segment, ContainsCandidate(ValueIs("車で行動した")));
    EXPECT_THAT(*segment, ContainsCandidate(ValueIs("車で")));
    EXPECT_THAT(*segment, ContainsCandidate(ValueIs("来るまで")));
    EXPECT_THAT(*segment, ContainsCandidate(ValueIs("くるまで")));
  }
}

// Confirm t13n (Hiragana to English) conversions twice work (b/427316871).
TEST(ImmutableConverterTest, T13nConversionTwice) {
  std::unique_ptr<MockDataAndImmutableConverter> data_and_converter =
      std::make_unique<MockDataAndImmutableConverter>();
  Segments segments;
  {
    Segment* segment = segments.add_segment();
    segment->set_key("ぐうぐる");
  }
  const ConversionRequest request;
  EXPECT_TRUE(data_and_converter->GetConverter()->Convert(request.options(),
                                                          &segments));
  ASSERT_EQ(segments.segments_size(), 1);

  const int index =
      GetCandidateIndexByValue("Google", segments.conversion_segment(0));
  ASSERT_NE(index, -1);

  {  // Make the existing segment HISTORY
    Segment& segment = *segments.mutable_segment(0);
    segment.set_segment_type(Segment::HISTORY);
    segment.move_candidate(index, 0);
    if (index != 0) {
      segment.mutable_candidate(0)->attributes |= Attribute::RERANKED;
    }
  }

  {  // Add a new segment for t13n conversion again.
    Segment* segment = segments.add_segment();
    segment->set_key("ぐーぐる");
  }
  EXPECT_TRUE(data_and_converter->GetConverter()->Convert(request.options(),
                                                          &segments));
  ASSERT_EQ(segments.segments_size(), 2);
  ASSERT_EQ(segments.conversion_segments_size(), 1);

  ASSERT_NE(GetCandidateIndexByValue("Google", segments.conversion_segment(0)),
            -1);
}

TEST(ImmutableConverterTest, ParticleOmissionBonusTest) {
  auto data_and_converter = std::make_unique<MockDataAndImmutableConverter>();
  const std::string kRequestKey = "あんけーとひかえる";

  int cost_bonus_2000 = 0;
  {
    Segments segments;
    Segment* segment = segments.add_segment();
    segment->set_key(kRequestKey);

    commands::Request request_proto;
    request_proto.mutable_decoder_experiment_params()
        ->set_particle_omission_transition_cost_bonus(2000);

    const ConversionRequest request =
        ConversionRequestBuilder()
            .SetRequest(request_proto)
            .SetRequestType(ConversionRequest::CONVERSION)
            .Build();

    EXPECT_TRUE(data_and_converter->GetConverter()->Convert(request.options(),
                                                            &segments));
    ASSERT_GT(segments.segments_size(), 0);
    ASSERT_GT(segments.segment(0).candidates_size(), 0);
    std::string converted_value;
    for (size_t i = 0; i < segments.segments_size(); ++i) {
      converted_value += segments.segment(i).candidate(0).value;
    }
    EXPECT_EQ(converted_value, "アンケート控える");
    cost_bonus_2000 = segments.segment(0).candidate(0).cost;
  }

  int cost_bonus_2001 = 0;
  {
    Segments segments;
    Segment* segment = segments.add_segment();
    segment->set_key(kRequestKey);

    commands::Request request_proto;
    request_proto.mutable_decoder_experiment_params()
        ->set_particle_omission_transition_cost_bonus(2001);

    const ConversionRequest request =
        ConversionRequestBuilder()
            .SetRequest(request_proto)
            .SetRequestType(ConversionRequest::CONVERSION)
            .Build();

    EXPECT_TRUE(data_and_converter->GetConverter()->Convert(request.options(),
                                                            &segments));
    ASSERT_GT(segments.segments_size(), 0);
    ASSERT_GT(segments.segment(0).candidates_size(), 0);
    std::string converted_value;
    for (size_t i = 0; i < segments.segments_size(); ++i) {
      converted_value += segments.segment(i).candidate(0).value;
    }
    EXPECT_EQ(converted_value, "アンケート控える");
    cost_bonus_2001 = segments.segment(0).candidate(0).cost;
  }

  // Cost of the first segment should be reduced by 1 for bonus 2001 compared to
  // 2000.
  EXPECT_EQ(cost_bonus_2000 - cost_bonus_2001, 1);
}

TEST(ImmutableConverterTest, ParticleOmissionBonusPredictionTest) {
  auto data_and_converter = std::make_unique<MockDataAndImmutableConverter>();
  const std::string kRequestKey = "あんけーとひかえる";

  int cost_bonus_2000 = 0;
  {
    Segments segments;
    Segment* segment = segments.add_segment();
    segment->set_key(kRequestKey);

    commands::Request request_proto;
    request_proto.mutable_decoder_experiment_params()
        ->set_particle_omission_transition_cost_bonus(2000);

    const ConversionRequest request =
        ConversionRequestBuilder()
            .SetRequest(request_proto)
            .SetRequestType(ConversionRequest::PREDICTION)
            .Build();

    EXPECT_TRUE(data_and_converter->GetConverter()->Convert(request.options(),
                                                            &segments));
    ASSERT_GT(segments.segments_size(), 0);
    ASSERT_GT(segments.segment(0).candidates_size(), 0);
    std::string converted_value;
    for (size_t i = 0; i < segments.segments_size(); ++i) {
      converted_value += segments.segment(i).candidate(0).value;
    }
    EXPECT_EQ(converted_value, "アンケート控える");
    cost_bonus_2000 = segments.segment(0).candidate(0).cost;
  }

  int cost_bonus_2001 = 0;
  {
    Segments segments;
    Segment* segment = segments.add_segment();
    segment->set_key(kRequestKey);

    commands::Request request_proto;
    request_proto.mutable_decoder_experiment_params()
        ->set_particle_omission_transition_cost_bonus(2001);

    const ConversionRequest request =
        ConversionRequestBuilder()
            .SetRequest(request_proto)
            .SetRequestType(ConversionRequest::PREDICTION)
            .Build();

    EXPECT_TRUE(data_and_converter->GetConverter()->Convert(request.options(),
                                                            &segments));
    ASSERT_GT(segments.segments_size(), 0);
    ASSERT_GT(segments.segment(0).candidates_size(), 0);
    std::string converted_value;
    for (size_t i = 0; i < segments.segments_size(); ++i) {
      converted_value += segments.segment(i).candidate(0).value;
    }
    EXPECT_EQ(converted_value, "アンケート控える");
    cost_bonus_2001 = segments.segment(0).candidate(0).cost;
  }

  // Cost of the first segment should be reduced by 1 for bonus 2001 compared to
  // 2000.
  EXPECT_EQ(cost_bonus_2000 - cost_bonus_2001, 1);
}

TEST(ImmutableConverterTest,
     NormalizeHistorySegmentsClearsInconsistentInnerSegmentBoundary) {
  auto data_and_converter = std::make_unique<MockDataAndImmutableConverter>();
  Segments segments;

  Segment* history_segment = segments.add_segment();
  history_segment->set_key("１２");
  history_segment->set_segment_type(Segment::HISTORY);
  Candidate* history_cand = history_segment->add_candidate();
  history_cand->key = "１２";
  history_cand->value = "１２";
  history_cand->content_key = "１２";
  history_cand->content_value = "１２";
  history_cand->inner_segment_boundary =
      converter::BuildInnerSegmentBoundary({{6, 6, 6, 6}}, "１２", "１２");
  ASSERT_FALSE(history_cand->inner_segment_boundary.empty());

  Segment* conversion_segment = segments.add_segment();
  conversion_segment->set_key("がつ");

  const ConversionRequest request =
      ConversionRequestBuilder()
          .SetRequestType(ConversionRequest::CONVERSION)
          .Build();
  EXPECT_TRUE(data_and_converter->GetConverter()->Convert(request.options(),
                                                          &segments));
  ASSERT_EQ(segments.history_segments_size(), 1);
  EXPECT_EQ(segments.history_segment(0).key(), "2");
  EXPECT_EQ(segments.history_segment(0).candidate(0).key, "12");
  EXPECT_EQ(segments.history_segment(0).candidate(0).value, "2");
  EXPECT_TRUE(
      segments.history_segment(0).candidate(0).inner_segment_boundary.empty());
}

TEST(ImmutableConverterTest, ConvertResetsJasmineAppliedOnNonAppliedPaths) {
  auto data_and_converter = std::make_unique<MockDataAndImmutableConverter>();
  const ImmutableConverter* converter = data_and_converter->GetConverter();

  // PREDICTION path must reset jasmine_applied to false.
  {
    Segments segments;
    segments.add_segment()->set_key("あい");
    segments.set_jasmine_applied(true);
    const ConversionRequest request =
        ConversionRequestBuilder()
            .SetRequestType(ConversionRequest::PREDICTION)
            .Build();
    EXPECT_TRUE(converter->Convert(request.options(), &segments));
    EXPECT_FALSE(segments.jasmine_applied());
  }

  // Resized CONVERSION path must reset jasmine_applied to false.
  {
    Segments segments;
    segments.InitForConvert("あいうえお");
    constexpr std::array<uint8_t, 2> kNewSizes = {2, 3};
    ASSERT_TRUE(segments.Resize(0, kNewSizes));
    segments.set_jasmine_applied(true);
    const ConversionRequest request =
        ConversionRequestBuilder()
            .SetRequestType(ConversionRequest::CONVERSION)
            .Build();
    EXPECT_TRUE(converter->Convert(request.options(), &segments));
    EXPECT_FALSE(segments.jasmine_applied());
  }

  // CONVERSION path when Jasmine engine is unavailable resets jasmine_applied
  // to false (the true path is covered by jasmine_mozc_eval_main E2E).
  {
    Segments segments;
    segments.add_segment()->set_key("あい");
    segments.set_jasmine_applied(true);
    const ConversionRequest request =
        ConversionRequestBuilder()
            .SetRequestType(ConversionRequest::CONVERSION)
            .Build();
    EXPECT_TRUE(converter->Convert(request.options(), &segments));
    EXPECT_FALSE(segments.jasmine_applied());
  }
}

TEST(ImmutableConverterTest, DynamicCompoundNumberNodesInLattice) {
  auto data_and_converter = std::make_unique<MockDataAndImmutableConverter>();
  auto peer = data_and_converter->GetConverterTestPeer();

  auto has_node = [&](const Lattice& lattice, size_t begin_pos,
                      absl::string_view key, absl::string_view value) {
    for (const Node* n : lattice.begin_nodes(begin_pos)) {
      if (n->key == key && n->value == value) {
        return true;
      }
    }
    return false;
  };

  const ConversionRequest request =
      ConversionRequestBuilder()
          .SetRequestType(ConversionRequest::CONVERSION)
          .Build();

  // Mid-reading compound number: "じそくよんじゅうごきろ"
  {
    Segments segments;
    segments.add_segment()->set_key("じそくよんじゅうごきろ");
    Lattice lattice;
    ASSERT_TRUE(peer.MakeLattice(request.options(), &segments, &lattice));
    const size_t num_pos = std::string("じそく").size();
    EXPECT_TRUE(has_node(lattice, num_pos, "よんじゅうご", "45"));
    EXPECT_TRUE(has_node(lattice, num_pos, "よんじゅうご", "四十五"));
  }

  // Year-style 4-digit compound numbers: 1991 and 2005
  {
    Segments segments;
    segments.add_segment()->set_key("せんきゅうひゃくきゅうじゅういちねん");
    Lattice lattice;
    ASSERT_TRUE(peer.MakeLattice(request.options(), &segments, &lattice));
    EXPECT_TRUE(
        has_node(lattice, 0, "せんきゅうひゃくきゅうじゅういち", "1991"));
    EXPECT_TRUE(
        has_node(lattice, 0, "せんきゅうひゃくきゅうじゅういち", "千九百九十一"));
  }
  {
    Segments segments;
    segments.add_segment()->set_key("にせんごねん");
    Lattice lattice;
    ASSERT_TRUE(peer.MakeLattice(request.options(), &segments, &lattice));
    EXPECT_TRUE(has_node(lattice, 0, "にせんご", "2005"));
    EXPECT_TRUE(has_node(lattice, 0, "にせんご", "二千五"));
  }

  // Big-digit compound number <= 6 digits emits both mixed and plain arabic.
  {
    Segments segments;
    segments.add_segment()->set_key("いちまんにせんえん");
    Lattice lattice;
    ASSERT_TRUE(peer.MakeLattice(request.options(), &segments, &lattice));
    EXPECT_TRUE(has_node(lattice, 0, "いちまんにせん", "1万2000"));
    EXPECT_TRUE(has_node(lattice, 0, "いちまんにせん", "12000"));
    EXPECT_TRUE(has_node(lattice, 0, "いちまんにせん", "一万二千"));
  }

  // Multi-digit single-token units (e.g. "じゅう" -> 10) and trailing "く"
  // (e.g. "にじゅうく" -> 29).
  {
    Segments segments;
    segments.add_segment()->set_key("じゅうねん");
    Lattice lattice;
    ASSERT_TRUE(peer.MakeLattice(request.options(), &segments, &lattice));
    EXPECT_TRUE(has_node(lattice, 0, "じゅう", "10"));
    EXPECT_TRUE(has_node(lattice, 0, "じゅう", "十"));
  }
  {
    Segments segments;
    segments.add_segment()->set_key("にじゅうく");
    Lattice lattice;
    ASSERT_TRUE(peer.MakeLattice(request.options(), &segments, &lattice));
    EXPECT_TRUE(has_node(lattice, 0, "にじゅうく", "29"));
    EXPECT_TRUE(has_node(lattice, 0, "にじゅうく", "二十九"));
  }
  {
    Segments segments;
    segments.add_segment()->set_key("じゅっかい");
    Lattice lattice;
    ASSERT_TRUE(peer.MakeLattice(request.options(), &segments, &lattice));
    EXPECT_TRUE(has_node(lattice, 0, "じゅっ", "10"));
  }
  {
    Segments segments;
    segments.add_segment()->set_key("にじゅっかい");
    Lattice lattice;
    ASSERT_TRUE(peer.MakeLattice(request.options(), &segments, &lattice));
    EXPECT_TRUE(has_node(lattice, 0, "にじゅっ", "20"));
  }

  // Phonological boundary and stop-suffix guards prevent false positives.
  {
    Segments segments;
    segments.add_segment()->set_key("じゅうしょ");
    Lattice lattice;
    ASSERT_TRUE(peer.MakeLattice(request.options(), &segments, &lattice));
    EXPECT_FALSE(has_node(lattice, 0, "じゅうし", "14"));
  }
  {
    Segments segments;
    segments.add_segment()->set_key("にせんち");
    Lattice lattice;
    ASSERT_TRUE(peer.MakeLattice(request.options(), &segments, &lattice));
    EXPECT_FALSE(has_node(lattice, 0, "にせん", "2000"));
  }
  {
    Segments segments;
    segments.add_segment()->set_key("さんひゃく");
    Lattice lattice;
    ASSERT_TRUE(peer.MakeLattice(request.options(), &segments, &lattice));
    EXPECT_FALSE(has_node(lattice, 0, "さんひゃく", "300"));
  }
  {
    Segments segments;
    segments.add_segment()->set_key("しちじゅう");
    Lattice lattice;
    ASSERT_TRUE(peer.MakeLattice(request.options(), &segments, &lattice));
    EXPECT_FALSE(has_node(lattice, 0, "しちじゅう", "70"));
  }
  {
    Segments segments;
    segments.add_segment()->set_key("じゅうかい");
    Lattice lattice;
    ASSERT_TRUE(peer.MakeLattice(request.options(), &segments, &lattice));
    EXPECT_FALSE(has_node(lattice, 0, "じゅう", "10"));
  }
  {
    Segments segments;
    segments.add_segment()->set_key("にじゅうかい");
    Lattice lattice;
    ASSERT_TRUE(peer.MakeLattice(request.options(), &segments, &lattice));
    EXPECT_FALSE(has_node(lattice, 0, "にじゅう", "20"));
  }
}

namespace {

template <typename T>
void AppendTestLE(std::vector<uint8_t>* buf, T v) {
  const size_t pos = buf->size();
  buf->resize(pos + sizeof(T));
  std::memcpy(buf->data() + pos, &v, sizeof(T));
}

std::vector<uint8_t> EncodeTestEF(const std::vector<uint64_t>& vals) {
  const uint64_t n = vals.size();
  const uint64_t u = (n > 0) ? (vals.back() + 1) : 1;
  uint32_t l = 0;
  if (n > 0 && u > n) {
    const uint64_t ratio = u / n;
    while ((uint64_t{1} << (l + 1)) <= ratio) ++l;
  }
  const uint64_t low_bits = n * l;
  std::vector<uint64_t> low_words((low_bits + 63) / 64 + 1, 0);
  const uint64_t low_mask = (l == 0) ? 0ULL : ((uint64_t{1} << l) - 1ULL);
  const uint64_t max_high = (n > 0) ? ((vals.back() >> l) + n + 1) : 1;
  std::vector<uint64_t> high_words((max_high + 63) / 64 + 1, 0);
  std::vector<uint32_t> sel;
  for (uint64_t i = 0; i < n; ++i) {
    const uint64_t v = vals[i];
    if (l > 0) {
      const uint64_t lv = v & low_mask;
      const uint64_t bp = i * l;
      const size_t w = static_cast<size_t>(bp >> 6);
      const uint32_t off = static_cast<uint32_t>(bp & 63);
      low_words[w] |= (lv << off);
      if (off + l > 64) low_words[w + 1] |= (lv >> (64 - off));
    }
    const uint64_t pos = (v >> l) + i;
    high_words[pos >> 6] |= (uint64_t{1} << (pos & 63));
    if ((i & 255) == 0) sel.push_back(static_cast<uint32_t>(pos));
  }
  std::vector<uint8_t> buf;
  AppendTestLE<uint64_t>(&buf, n);
  AppendTestLE<uint64_t>(&buf, u);
  AppendTestLE<uint32_t>(&buf, l);
  AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(sel.size()));
  AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(low_words.size()));
  AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(high_words.size()));
  for (uint32_t p : sel) AppendTestLE<uint32_t>(&buf, p);
  for (uint64_t w : low_words) AppendTestLE<uint64_t>(&buf, w);
  for (uint64_t w : high_words) AppendTestLE<uint64_t>(&buf, w);
  return buf;
}

std::u16string TestUtf8ToUtf16(absl::string_view s) {
  std::u16string out;
  size_t i = 0;
  while (i < s.size()) {
    const uint8_t c = static_cast<uint8_t>(s[i]);
    uint32_t cp = 0;
    if (c < 0x80) {
      cp = c;
      i += 1;
    } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
      cp = ((c & 0x1F) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3F);
      i += 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
      cp = ((c & 0x0F) << 12) | ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 6) |
           (static_cast<uint8_t>(s[i + 2]) & 0x3F);
      i += 3;
    } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
      cp = ((c & 0x07) << 18) |
           ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 12) |
           ((static_cast<uint8_t>(s[i + 2]) & 0x3F) << 6) |
           (static_cast<uint8_t>(s[i + 3]) & 0x3F);
      i += 4;
    } else {
      i += 1;
      continue;
    }
    if (cp <= 0xFFFF) {
      out.push_back(static_cast<char16_t>(cp));
    } else {
      cp -= 0x10000;
      out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
      out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
    }
  }
  return out;
}

class ScopedTestJasmineEngine {
 public:
  // Creates a minimal Pack v2 + LightGBM model whose score increases with
  // unigram count (`ngram.lp_c`), then installs it as JasmineEngine::Default().
  ScopedTestJasmineEngine(
      const std::string& tag,
      std::vector<std::pair<std::string, uint64_t>> vocab_counts) {
    namespace fs = std::filesystem;
    dir_ = fs::temp_directory_path() / ("jasmine_mozc_imm_test_" + tag);
    fs::remove_all(dir_);
    fs::create_directories(dir_);

    // Sort by descending unigram count so uni.v2 is monotonically non-increasing.
    std::sort(vocab_counts.begin(), vocab_counts.end(),
              [](const auto& a, const auto& b) {
                if (a.second != b.second) return a.second > b.second;
                return a.first < b.first;
              });
    std::vector<std::pair<std::u16string, int32_t>> lex;
    std::vector<uint64_t> uni;
    std::vector<uint64_t> df;
    uint64_t total_n = 0;
    for (size_t i = 0; i < vocab_counts.size(); ++i) {
      lex.push_back(
          {TestUtf8ToUtf16(vocab_counts[i].first), static_cast<int32_t>(i)});
      uni.push_back(vocab_counts[i].second);
      df.push_back(std::max<uint64_t>(1, vocab_counts[i].second / 10));
      total_n += vocab_counts[i].second;
    }
    total_n = std::max<uint64_t>(total_n * 2, 10000);
    std::sort(lex.begin(), lex.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    auto write_bytes = [](const fs::path& p, const void* d, size_t n) {
      std::ofstream ofs(p, std::ios::binary);
      CHECK(ofs.good()) << p.string();
      if (n > 0) ofs.write(reinterpret_cast<const char*>(d), n);
    };

    // Write vocab.fc (single block of <= 16 words).
    {
      std::vector<uint16_t> lut;
      auto lut_idx = [&](uint16_t ch) -> uint8_t {
        for (size_t i = 0; i < lut.size(); ++i) {
          if (lut[i] == ch) return static_cast<uint8_t>(i);
        }
        lut.push_back(ch);
        return static_cast<uint8_t>(lut.size() - 1);
      };
      std::vector<uint8_t> data;
      for (size_t idx = 0; idx < lex.size(); ++idx) {
        const auto& cur = lex[idx].first;
        if (idx == 0) {
          data.push_back(static_cast<uint8_t>(cur.size()));
          for (char16_t ch : cur) {
            data.push_back(lut_idx(static_cast<uint16_t>(ch)));
          }
        } else {
          const auto& prev = lex[idx - 1].first;
          size_t lcp = 0;
          const size_t m = std::min(prev.size(), cur.size());
          while (lcp < m && prev[lcp] == cur[lcp]) ++lcp;
          data.push_back(static_cast<uint8_t>(lcp));
          data.push_back(static_cast<uint8_t>(cur.size() - lcp));
          for (size_t k = lcp; k < cur.size(); ++k) {
            data.push_back(lut_idx(static_cast<uint16_t>(cur[k])));
          }
        }
      }
      std::vector<uint8_t> perm((lex.size() * 21 + 7) / 8 + 8, 0);
      for (size_t idx = 0; idx < lex.size(); ++idx) {
        const uint64_t bp = idx * 21;
        const size_t byte_pos = static_cast<size_t>(bp >> 3);
        const uint32_t bit_off = static_cast<uint32_t>(bp & 7);
        const uint64_t shifted =
            static_cast<uint64_t>(lex[idx].second) << bit_off;
        for (int k = 0; k < 4; ++k) {
          perm[byte_pos + k] |=
              static_cast<uint8_t>((shifted >> (k * 8)) & 0xFF);
        }
      }
      std::vector<uint8_t> buf;
      AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(lex.size()));
      AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(lut.size()));
      AppendTestLE<uint32_t>(&buf, 1);
      AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(data.size()));
      AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(perm.size()));
      AppendTestLE<uint32_t>(&buf, 16);
      for (uint16_t ch : lut) AppendTestLE<uint16_t>(&buf, ch);
      AppendTestLE<uint32_t>(&buf, 0);
      AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(data.size()));
      buf.insert(buf.end(), data.begin(), data.end());
      buf.insert(buf.end(), perm.begin(), perm.end());
      write_bytes(dir_ / "vocab.fc", buf.data(), buf.size());
    }

    // Write uni.v2 (vecs=0).
    {
      std::vector<uint64_t> starts;
      std::vector<uint64_t> vals;
      for (size_t i = 0; i < uni.size(); ++i) {
        if (i == 0 || uni[i] != uni[i - 1]) {
          starts.push_back(i);
          vals.push_back(uni[i]);
        }
      }
      starts.push_back(uni.size());
      std::vector<uint64_t> rev(vals.rbegin(), vals.rend());
      auto empty_ef = EncodeTestEF({});
      auto s1_starts = EncodeTestEF(starts);
      auto s1_rvals = EncodeTestEF(rev);
      std::vector<uint8_t> buf;
      AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(uni.size()));
      AppendTestLE<uint32_t>(&buf, 0);  // vecs
      AppendTestLE<uint32_t>(&buf, 0);  // seg0 size
      AppendTestLE<uint32_t>(&buf, 0);  // seg0 runs
      AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(empty_ef.size()));
      AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(empty_ef.size()));
      AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(uni.size()));
      AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(vals.size()));
      AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(s1_starts.size()));
      AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(s1_rvals.size()));
      buf.insert(buf.end(), empty_ef.begin(), empty_ef.end());
      buf.insert(buf.end(), empty_ef.begin(), empty_ef.end());
      buf.insert(buf.end(), s1_starts.begin(), s1_starts.end());
      buf.insert(buf.end(), s1_rvals.begin(), s1_rvals.end());
      write_bytes(dir_ / "uni.v2", buf.data(), buf.size());
    }

    // Write df.v2 (single block).
    {
      const uint32_t n = static_cast<uint32_t>(df.size());
      uint64_t mask = 0;
      uint64_t max_v = 0;
      std::vector<uint64_t> nz;
      for (uint32_t i = 0; i < n; ++i) {
        if (df[i] != 0) {
          mask |= (uint64_t{1} << i);
          nz.push_back(df[i]);
          if (df[i] > max_v) max_v = df[i];
        }
      }
      std::vector<uint8_t> data;
      uint8_t bw = 1;
      while (bw < 64 && (uint64_t{1} << bw) <= max_v) ++bw;
      data.push_back(bw);
      AppendTestLE<uint64_t>(&data, mask);
      const size_t base = data.size();
      data.resize(base + (nz.size() * bw + 7) / 8, 0);
      for (size_t ri = 0; ri < nz.size(); ++ri) {
        const size_t bp = ri * bw;
        for (uint8_t k = 0; k < bw; ++k) {
          if ((nz[ri] >> k) & 1ULL) {
            const size_t p = bp + k;
            data[base + (p >> 3)] |= static_cast<uint8_t>(1u << (p & 7));
          }
        }
      }
      std::vector<uint8_t> buf;
      AppendTestLE<uint32_t>(&buf, n);
      AppendTestLE<uint32_t>(&buf, 1);  // nb
      AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(data.size()));
      AppendTestLE<uint32_t>(&buf, 0);
      AppendTestLE<uint32_t>(&buf, static_cast<uint32_t>(data.size()));
      buf.insert(buf.end(), data.begin(), data.end());
      write_bytes(dir_ / "df.v2", buf.data(), buf.size());
    }

    const std::string meta =
        "pack_version=2\nV=" + std::to_string(uni.size()) +
        "\nN=" + std::to_string(total_n) +
        "\nchar_total=0\nvecs=0\ndim=0\n"
        "id_bits=21\nchar_bits=16\ncount_mode=log8\n"
        "w2v_mode=none\nw2v_which=none\n";
    write_bytes(dir_ / "meta.txt", meta.data(), meta.size());

    // Reward higher local.log_uni (= log1p(uni)) across 3 tiers:
    //   <= 4.0 (OOV: 0.0)         -> -2.0
    //   (4.0, 8.5] (mid: ~7.6..8) ->  1.0
    //   > 8.5 (high: ~9.2)        ->  4.0
    const std::string model = R"(tree
version=v4
feature_names=local.log_uni mozc.la_gap

Tree=0
num_leaves=3
split_feature=0 0
threshold=4.0 8.5
decision_type=10 10
left_child=-1 -2
right_child=1 -3
leaf_value=-2.0 1.0 4.0
end of trees
)";
    const fs::path model_path = dir_ / "model.txt";
    write_bytes(model_path, model.data(), model.size());

    auto eng_or =
        jasmine::JasmineEngine::Create(dir_.string(), model_path.string());
    CHECK(eng_or.ok()) << eng_or.status();
    engine_ = std::move(*eng_or);
    jasmine::JasmineEngine::SetDefaultForTesting(engine_.get());
  }

  ~ScopedTestJasmineEngine() {
    jasmine::JasmineEngine::SetDefaultForTesting(nullptr);
    engine_.reset();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

 private:
  std::filesystem::path dir_;
  std::unique_ptr<jasmine::JasmineEngine> engine_;
};

}  // namespace

TEST(ImmutableConverterTest, JasminePredictionAndPartialSuggestionNBest) {
  auto data_and_converter = std::make_unique<MockDataAndImmutableConverter>();
  const std::string kKey = "わたしのなまえはなかのです";

  // Find a real alternative NOR_NODE at pos 0 ("わたし") different from "私".
  std::string alt_first;
  {
    Segments base;
    base.add_segment()->set_key(kKey);
    const ConversionRequest req =
        ConversionRequestBuilder()
            .SetOptions({.request_type = ConversionRequest::CONVERSION,
                         .max_conversion_candidates_size = 10})
            .Build();
    ASSERT_TRUE(data_and_converter->GetConverter()->Convert(req.options(), &base));
    Lattice lat;
    ASSERT_TRUE(data_and_converter->GetConverterTestPeer().MakeLattice(
        req.options(), &base, &lat));
    for (const Node* n : lat.begin_nodes(0)) {
      if (n->node_type == Node::NOR_NODE && n->key == "わたし" &&
          !n->value.empty() && n->value != "私") {
        alt_first = n->value;
        break;
      }
    }
    ASSERT_FALSE(alt_first.empty());
  }

  // Boost alt_first to tier-high so Jasmine overrides Viterbi's "私".
  ScopedTestJasmineEngine jasmine_scope(
      "pred_nbest", {{alt_first, 10000}, {"私", 2000}});

  // Test PREDICTION, SUGGESTION, PARTIAL_PREDICTION, PARTIAL_SUGGESTION.
  for (const auto req_type : {ConversionRequest::PREDICTION,
                              ConversionRequest::SUGGESTION,
                              ConversionRequest::PARTIAL_PREDICTION,
                              ConversionRequest::PARTIAL_SUGGESTION}) {
    Segments segments;
    segments.add_segment()->set_key(kKey);
    const ConversionRequest req =
        ConversionRequestBuilder()
            .SetOptions({.request_type = req_type,
                         .max_conversion_candidates_size = 5})
            .Build();
    ASSERT_TRUE(
        data_and_converter->GetConverter()->Convert(req.options(), &segments));
    EXPECT_TRUE(segments.jasmine_applied()) << "req_type=" << req_type;
    ASSERT_EQ(segments.conversion_segments_size(), 1);
    const Segment& seg = segments.conversion_segment(0);
    ASSERT_GE(seg.candidates_size(), 2);
    EXPECT_TRUE(absl::StartsWith(seg.candidate(0).value, alt_first))
        << "top=" << seg.candidate(0).value << " expected prefix=" << alt_first;
    EXPECT_FALSE(seg.candidate(0).inner_segment_boundary.empty());
    if (req_type == ConversionRequest::SUGGESTION) {
      EXPECT_NE(seg.candidate(0).attributes & Attribute::REALTIME_CONVERSION,
                0);
      for (size_t i = 1; i < seg.candidates_size(); ++i) {
        EXPECT_EQ(seg.candidate(i).attributes & Attribute::REALTIME_CONVERSION,
                  0)
            << "i=" << i;
      }
    }
    // Monotonic costs and LM costs (trans(0, lid) + wcost) across N-best
    // candidates so DictionaryPredictor::GetLMCost() preserves Jasmine order.
    const Connector& conn = data_and_converter->GetModules()->GetConnector();
    for (size_t i = 1; i < seg.candidates_size(); ++i) {
      EXPECT_LE(seg.candidate(i - 1).cost, seg.candidate(i).cost);
      const int lm_prev = conn.GetTransitionCost(0, seg.candidate(i - 1).lid) +
                          seg.candidate(i - 1).wcost;
      const int lm_cur = conn.GetTransitionCost(0, seg.candidate(i).lid) +
                         seg.candidate(i).wcost;
      EXPECT_LT(lm_prev, lm_cur) << "i=" << i;
    }
  }

  // Mobile create_partial_candidates=true mode bypasses Jasmine and falls back
  // to the standard Mozc path (preserving partial-candidate filtering, such as
  // user-dictionary suppression entries).
  {
    Segments segments;
    segments.add_segment()->set_key(kKey);
    const ConversionRequest req =
        ConversionRequestBuilder()
            .SetOptions({.request_type = ConversionRequest::PREDICTION,
                         .max_conversion_candidates_size = 10,
                         .create_partial_candidates = true})
            .Build();
    ASSERT_TRUE(
        data_and_converter->GetConverter()->Convert(req.options(), &segments));
    EXPECT_FALSE(segments.jasmine_applied());
    ASSERT_EQ(segments.conversion_segments_size(), 1);
    const Segment& seg = segments.conversion_segment(0);
    ASSERT_GT(seg.candidates_size(), 1);
    bool has_partial = false;
    std::string first_partial_key;
    std::string first_partial_value;
    for (size_t i = 0; i < seg.candidates_size(); ++i) {
      if (seg.candidate(i).key.size() < kKey.size() &&
          absl::StartsWith(kKey, seg.candidate(i).key)) {
        has_partial = true;
        first_partial_key = seg.candidate(i).key;
        first_partial_value = seg.candidate(i).value;
        break;
      }
    }
    ASSERT_TRUE(has_partial);

    // Suppressing the first-segment partial candidate must filter it out via
    // the fallback path.
    user_dictionary::UserDictionaryStorage storage;
    auto* dict = storage.add_dictionaries();
    auto* entry = dict->add_entries();
    entry->set_key(first_partial_key);
    entry->set_value(first_partial_value);
    entry->set_pos(user_dictionary::UserDictionary::SUPPRESSION_WORD);
    ASSERT_TRUE(
        data_and_converter->GetModules()->GetUserDictionary().Load(storage));

    Segments suppressed_segments;
    suppressed_segments.add_segment()->set_key(kKey);
    ASSERT_TRUE(data_and_converter->GetConverter()->Convert(
        req.options(), &suppressed_segments));
    EXPECT_FALSE(suppressed_segments.jasmine_applied());
    const Segment& suppressed_seg = suppressed_segments.conversion_segment(0);
    for (size_t i = 0; i < suppressed_seg.candidates_size(); ++i) {
      EXPECT_FALSE(suppressed_seg.candidate(i).key == first_partial_key &&
                   suppressed_seg.candidate(i).value == first_partial_value)
          << "Suppressed partial candidate should be filtered out: "
          << first_partial_value;
    }
  }

  // Non-zero bos_id must bypass Jasmine and fall back cleanly.
  {
    Segments segments;
    segments.add_segment()->set_key(kKey);
    const ConversionRequest req =
        ConversionRequestBuilder()
            .SetOptions({.request_type = ConversionRequest::PREDICTION,
                         .max_conversion_candidates_size = 5,
                         .bos_id = 1})
            .Build();
    ASSERT_TRUE(
        data_and_converter->GetConverter()->Convert(req.options(), &segments));
    EXPECT_FALSE(segments.jasmine_applied());
  }
}

TEST(ImmutableConverterTest, JasmineConversionResizedAndFixedValue) {
  auto data_and_converter = std::make_unique<MockDataAndImmutableConverter>();

  // Find alternative NOR_NODE for "わたし" different from "私".
  std::string alt_second;
  {
    Segments base;
    base.add_segment()->set_key("わたしです");
    const ConversionRequest req =
        ConversionRequestBuilder()
            .SetRequestType(ConversionRequest::CONVERSION)
            .Build();
    Lattice lat;
    ASSERT_TRUE(data_and_converter->GetConverterTestPeer().MakeLattice(
        req.options(), &base, &lat));
    for (const Node* n : lat.begin_nodes(0)) {
      if (n->node_type == Node::NOR_NODE && n->key == "わたし" &&
          !n->value.empty() && n->value != "私") {
        alt_second = n->value;
        break;
      }
    }
    ASSERT_FALSE(alt_second.empty());
  }

  ScopedTestJasmineEngine jasmine_scope(
      "resized_fixed", {{alt_second, 10000}, {"私", 2000}});

  // 1) Resized segments with FIXED_BOUNDARY + FREE.
  {
    Segments segments;
    segments.set_resized(true);
    Segment* s0 = segments.add_segment();
    s0->set_key("なまえは");
    s0->set_segment_type(Segment::FIXED_BOUNDARY);
    Segment* s1 = segments.add_segment();
    s1->set_key("わたしです");
    s1->set_segment_type(Segment::FREE);

    const ConversionRequest req =
        ConversionRequestBuilder()
            .SetOptions({.request_type = ConversionRequest::CONVERSION,
                         .max_conversion_candidates_size = 10})
            .Build();
    ASSERT_TRUE(
        data_and_converter->GetConverter()->Convert(req.options(), &segments));
    EXPECT_TRUE(segments.jasmine_applied());
    ASSERT_GE(segments.conversion_segments_size(), 2);
    EXPECT_EQ(segments.conversion_segment(0).key(), "なまえは");
    EXPECT_EQ(segments.conversion_segment(0).segment_type(),
              Segment::FIXED_BOUNDARY);
    EXPECT_TRUE(
        absl::StartsWith(segments.conversion_segment(1).candidate(0).value,
                         alt_second))
        << "seg1=" << segments.conversion_segment(1).candidate(0).value;
  }

  // 2) Partially committed segments with FIXED_VALUE + FREE.
  {
    Segments segments;
    Segment* s0 = segments.add_segment();
    s0->set_key("なまえは");
    s0->set_segment_type(Segment::FIXED_VALUE);
    Candidate* fixed_c = s0->add_candidate();
    fixed_c->key = "なまえは";
    fixed_c->value = "ナマエハ";
    fixed_c->content_key = "なまえ";
    fixed_c->content_value = "ナマエ";

    Segment* s1 = segments.add_segment();
    s1->set_key("わたしです");
    s1->set_segment_type(Segment::FREE);

    const ConversionRequest req =
        ConversionRequestBuilder()
            .SetOptions({.request_type = ConversionRequest::CONVERSION,
                         .max_conversion_candidates_size = 10})
            .Build();
    ASSERT_TRUE(
        data_and_converter->GetConverter()->Convert(req.options(), &segments));
    EXPECT_TRUE(segments.jasmine_applied());
    ASSERT_GE(segments.conversion_segments_size(), 2);
    EXPECT_EQ(segments.conversion_segment(0).candidate(0).value, "ナマエハ");
    EXPECT_TRUE(
        absl::StartsWith(segments.conversion_segment(1).candidate(0).value,
                         alt_second))
        << "seg1=" << segments.conversion_segment(1).candidate(0).value;
  }

  // 3) Resized segments with adjacent FREE segments [FIXED_BOUNDARY][FREE][FREE]
  // where a lattice word ("わたし") spans the FREE|FREE boundary. Jasmine must
  // respect Viterbi's per-segment boundary and never pick boundary-crossing
  // nodes with stale/uninitialized Viterbi costs.
  {
    Segments segments;
    segments.set_resized(true);
    Segment* s0 = segments.add_segment();
    s0->set_key("なまえは");
    s0->set_segment_type(Segment::FIXED_BOUNDARY);
    Segment* s1 = segments.add_segment();
    s1->set_key("わた");
    s1->set_segment_type(Segment::FREE);
    Segment* s2 = segments.add_segment();
    s2->set_key("しです");
    s2->set_segment_type(Segment::FREE);

    const ConversionRequest req =
        ConversionRequestBuilder()
            .SetOptions({.request_type = ConversionRequest::CONVERSION,
                         .max_conversion_candidates_size = 10})
            .Build();
    ASSERT_TRUE(
        data_and_converter->GetConverter()->Convert(req.options(), &segments));
    EXPECT_TRUE(segments.jasmine_applied());
    ASSERT_GE(segments.conversion_segments_size(), 3);
    EXPECT_EQ(segments.conversion_segment(0).key(), "なまえは");
    EXPECT_EQ(segments.conversion_segment(1).key(), "わた");
    EXPECT_GT(segments.conversion_segment(1).candidates_size(), 0);
    EXPECT_GT(segments.conversion_segment(2).candidates_size(), 0);
  }
}

TEST(ImmutableConverterTest, JasmineConversionSegmentCandidatePromotion) {
  auto data_and_converter = std::make_unique<MockDataAndImmutableConverter>();
  const std::string kKey = "わたし";

  // First run baseline without Jasmine to find the 1st candidate and a candidate
  // ranked at index >= 2 that also exists as a NOR_NODE in the lattice.
  std::string top_val;
  std::string promoted_val;
  {
    Segments base;
    base.add_segment()->set_key(kKey);
    const ConversionRequest req =
        ConversionRequestBuilder()
            .SetOptions({.request_type = ConversionRequest::CONVERSION,
                         .max_conversion_candidates_size = 20})
            .Build();
    ASSERT_TRUE(
        data_and_converter->GetConverter()->Convert(req.options(), &base));
    ASSERT_EQ(base.conversion_segments_size(), 1);
    const Segment& seg = base.conversion_segment(0);
    ASSERT_GE(seg.candidates_size(), 3);
    top_val = seg.candidate(0).value;

    Lattice lat;
    Segments lat_segs;
    lat_segs.add_segment()->set_key(kKey);
    ASSERT_TRUE(data_and_converter->GetConverterTestPeer().MakeLattice(
        req.options(), &lat_segs, &lat));
    for (size_t i = 2; i < seg.candidates_size(); ++i) {
      const std::string& val = seg.candidate(i).value;
      for (const Node* n : lat.begin_nodes(0)) {
        if (n->node_type == Node::NOR_NODE && n->key == kKey &&
            n->value == val) {
          promoted_val = val;
          break;
        }
      }
      if (!promoted_val.empty()) break;
    }
    ASSERT_FALSE(promoted_val.empty());
  }

  // Give top_val tier-high (score 4.0) and promoted_val tier-mid (score 1.0),
  // while all other candidates are OOV (score -2.0). Jasmine keeps top_val at
  // rank 0 and promotes promoted_val to rank 1.
  ScopedTestJasmineEngine jasmine_scope(
      "seg_promote", {{top_val, 10000}, {promoted_val, 2500}});

  Segments segments;
  segments.add_segment()->set_key(kKey);
  const ConversionRequest req =
      ConversionRequestBuilder()
          .SetOptions({.request_type = ConversionRequest::CONVERSION,
                       .max_conversion_candidates_size = 20})
          .Build();
  ASSERT_TRUE(
      data_and_converter->GetConverter()->Convert(req.options(), &segments));
  EXPECT_TRUE(segments.jasmine_applied());
  ASSERT_EQ(segments.conversion_segments_size(), 1);
  const Segment& seg = segments.conversion_segment(0);
  ASSERT_GE(seg.candidates_size(), 2);
  EXPECT_EQ(seg.candidate(0).value, top_val);
  EXPECT_EQ(seg.candidate(1).value, promoted_val);
}

TEST(ImmutableConverterTest, JasmineSkippedOnUserDictionaryNode) {
  auto data_and_converter = std::make_unique<MockDataAndImmutableConverter>();

  user_dictionary::UserDictionaryStorage storage;
  auto* dict = storage.add_dictionaries();
  auto* entry = dict->add_entries();
  entry->set_key("わたしの");
  entry->set_value("ユーザー辞書語");
  entry->set_pos(user_dictionary::UserDictionary::NOUN);
  ASSERT_TRUE(data_and_converter->GetModules()->GetUserDictionary().Load(storage));

  // Even with Jasmine heavily boosting "私", user-dictionary selection must
  // skip Jasmine completely in both CONVERSION and PREDICTION.
  ScopedTestJasmineEngine jasmine_scope("user_dict_skip", {{"私", 10000}});

  for (const auto req_type :
       {ConversionRequest::CONVERSION, ConversionRequest::PREDICTION}) {
    Segments segments;
    segments.add_segment()->set_key("わたしの");
    const ConversionRequest req =
        ConversionRequestBuilder()
            .SetOptions({.request_type = req_type,
                         .max_conversion_candidates_size = 10})
            .Build();
    ASSERT_TRUE(
        data_and_converter->GetConverter()->Convert(req.options(), &segments));
    EXPECT_FALSE(segments.jasmine_applied()) << "req_type=" << req_type;
    ASSERT_GE(segments.conversion_segments_size(), 1);
    EXPECT_EQ(segments.conversion_segment(0).candidate(0).value,
              "ユーザー辞書語");
  }
}

TEST(ImmutableConverterTest, JasminePredictionFiltersHighCostTrailingCandidates) {
  auto data_and_converter = std::make_unique<MockDataAndImmutableConverter>();
  const Connector& conn = data_and_converter->GetModules()->GetConnector();
  const dictionary::PosMatcher& pos_matcher =
      data_and_converter->GetModules()->GetPosMatcher();

  const uint16_t noun_id = pos_matcher.GetGeneralNounId();
  // Find a second POS id such that transition(noun_id, pos_b) exceeds
  // CandidateFilter's kMinStructureCostOffset (1151) while staying below the
  // standalone structure-cost cutoff (1151 + 3453 = 4604), so filtering
  // specifically relies on comparing the candidate's cost against top_candidate_.
  uint16_t high_trans_pos = 0;
  for (uint16_t pos = 1; pos < 1000; ++pos) {
    if (pos == noun_id || pos_matcher.IsIsolatedWord(pos) ||
        pos_matcher.IsGeneralSymbol(pos) || pos_matcher.IsFunctional(pos) ||
        pos == pos_matcher.GetLastNameId() ||
        pos == pos_matcher.GetFirstNameId()) {
      continue;
    }
    const int trans = conn.GetTransitionCost(noun_id, pos);
    if (trans > 1500 && trans < 3500) {
      high_trans_pos = pos;
      break;
    }
  }
  ASSERT_NE(high_trans_pos, 0);

  // Rank order from Jasmine (higher unigram count -> higher score):
  //   1. "愛宇"        (single node, low cost)            -> kept as top
  //   2. "亜" + "意宇" (2 nodes, very high cost & trans)  -> must be filtered out
  //   3. "相雨"        (single node, low cost, OOV)       -> kept
  ScopedTestJasmineEngine jasmine_scope(
      "pred_filter_high_cost",
      {{"愛宇", 10000}, {"亜", 2500}, {"意宇", 2500}});

  const std::string kKey = "あいう";
  const std::string kFirstKey = "あ";
  const std::string kRestKey = "いう";

  auto run_with_trailing_wcost = [&](int32_t trailing_wcost,
                                     Segments* segments) {
    Lattice lattice;
    lattice.SetKey(kKey);
    auto add_node = [&](size_t begin_pos, absl::string_view key,
                        absl::string_view value, uint16_t lid, uint16_t rid,
                        int32_t wcost) {
      Node* n = lattice.NewNode();
      n->key = std::string(key);
      n->value = std::string(value);
      n->lid = lid;
      n->rid = rid;
      n->wcost = wcost;
      n->node_type = Node::NOR_NODE;
      lattice.Insert(begin_pos, n);
    };

    add_node(0, kKey, "愛宇", noun_id, noun_id, 100);
    add_node(0, kFirstKey, "亜", noun_id, noun_id, trailing_wcost);
    add_node(kFirstKey.size(), kRestKey, "意宇", high_trans_pos, high_trans_pos,
             trailing_wcost);
    add_node(0, kKey, "相雨", noun_id, noun_id, 200);

    segments->add_segment()->set_key(kKey);
    const ConversionRequest req =
        ConversionRequestBuilder()
            .SetOptions({.request_type = ConversionRequest::PREDICTION,
                         .max_conversion_candidates_size = 10})
            .Build();
    ASSERT_TRUE(data_and_converter->GetConverterTestPeer()
                    .TryApplyJasmineForPrediction(req.options(), &lattice,
                                                  segments));
    EXPECT_TRUE(segments->jasmine_applied());
    ASSERT_EQ(segments->conversion_segments_size(), 1);
  };

  // Control: when the 2-node candidate has low cost, Jasmine emits it and
  // CandidateFilter accepts it.
  {
    Segments segments;
    run_with_trailing_wcost(/*trailing_wcost=*/100, &segments);
    const Segment& seg = segments.conversion_segment(0);
    ASSERT_GE(seg.candidates_size(), 3);
    EXPECT_EQ(seg.candidate(0).value, "愛宇");
    EXPECT_NE(GetCandidateIndexByValue("亜意宇", seg), -1);
    EXPECT_NE(GetCandidateIndexByValue("相雨", seg), -1);
  }

  // Regression: when the 2-node candidate has a much higher cost than the top
  // candidate, CandidateFilter must compare against the preserved top candidate
  // and filter "亜意宇" out while keeping "愛宇" and "相雨".
  {
    Segments segments;
    run_with_trailing_wcost(/*trailing_wcost=*/10000, &segments);
    const Segment& seg = segments.conversion_segment(0);
    ASSERT_GE(seg.candidates_size(), 2);
    EXPECT_EQ(seg.candidate(0).value, "愛宇");
    EXPECT_NE(GetCandidateIndexByValue("相雨", seg), -1);
    EXPECT_EQ(GetCandidateIndexByValue("亜意宇", seg), -1);
  }
}

}  // namespace mozc
