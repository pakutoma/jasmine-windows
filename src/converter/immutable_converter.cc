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
#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/no_destructor.h"
#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "base/container/trie.h"
#include "base/japanese_util.h"
#include "base/port.h"
#include "base/strings/unicode.h"
#include "base/util.h"
#include "base/vlog.h"
#include "converter/attribute.h"
#include "converter/caching_connector.h"
#include "converter/candidate.h"
#include "converter/candidate_filter.h"
#include "converter/connector.h"
#include "converter/inner_segment.h"
#include "converter/jasmine/jasmine_engine.h"
#include "converter/jasmine/jasmine_reranker.h"
#include "converter/key_corrector.h"
#include "converter/lattice.h"
#include "converter/nbest_generator.h"
#include "converter/node.h"
#include "converter/node_allocator.h"
#include "converter/node_list_builder.h"
#include "converter/segmenter.h"
#include "converter/segments.h"
#include "dictionary/dictionary_interface.h"
#include "dictionary/dictionary_token.h"
#include "dictionary/pos_group.h"
#include "dictionary/pos_matcher.h"
#include "engine/modules.h"
#include "request/options.h"

namespace mozc {
namespace {

using ::mozc::converter::Attribute;
using ::mozc::converter::Candidate;
using ::mozc::dictionary::DictionaryInterface;
using ::mozc::dictionary::Token;

constexpr size_t kMaxSegmentsSize = 256;
constexpr size_t kMaxCharLength = 1024;
constexpr size_t kMaxCharLengthForReverseConversion = 600;  // 200 chars in UTF8
constexpr int kMaxCost = 32767;
constexpr int kMinCost = -32767;
constexpr int kDefaultNumberCost = 3000;
constexpr int kMaxNodesSize = 8192;

class KeyCorrectedNodeListBuilder : public BaseNodeListBuilder {
 public:
  KeyCorrectedNodeListBuilder(size_t pos, absl::string_view original_lookup_key,
                              const KeyCorrector& key_corrector,
                              NodeAllocator* allocator)
      : BaseNodeListBuilder(allocator, kMaxNodesSize),
        pos_(pos),
        original_lookup_key_(original_lookup_key),
        key_corrector_(key_corrector) {}

  ResultType OnToken(absl::string_view key, absl::string_view actual_key,
                     Token token) override {
    const size_t offset =
        key_corrector_.GetOriginalOffset(pos_, token.key.size());
    if (!KeyCorrector::IsValidPosition(offset) || offset == 0) {
      return TRAVERSE_NEXT_KEY;
    }
    Node* node = NewNodeFromToken(std::move(token));
    node->key.assign(original_lookup_key_, pos_, offset);
    node->wcost += KeyCorrector::GetCorrectedCostPenalty(node->key);
    AppendToResult(node);
    return TRAVERSE_CONTINUE;
  }

 private:
  const size_t pos_;
  const absl::string_view original_lookup_key_;
  const KeyCorrector& key_corrector_;
};

void InsertCorrectedNodes(size_t pos, absl::string_view key,
                          const ConversionOptions& options,
                          const KeyCorrector* key_corrector,  // nullable
                          const DictionaryInterface& dictionary,
                          Lattice* lattice) {
  if (key_corrector == nullptr) {
    return;
  }
  absl::string_view prefix = key_corrector->GetCorrectedPrefix(pos);
  if (prefix.empty()) {
    return;
  }
  KeyCorrectedNodeListBuilder builder(pos, key, *key_corrector,
                                      lattice->node_allocator());
  dictionary.LookupPrefix(prefix, options, &builder);
  lattice->Insert(pos, builder.result_view());
}

bool IsNumber(const char c) { return c >= '0' && c <= '9'; }

bool ContainsWhiteSpacesOnly(const absl::string_view s) {
  for (const char32_t codepoint : Utf8AsChars32(s)) {
    switch (codepoint) {
      case 0x09:    // TAB
      case 0x20:    // Half-width space
      case 0x3000:  // Full-width space
        break;
      default:
        return false;
    }
  }
  return true;
}

// <number, suffix>
std::pair<absl::string_view, absl::string_view> DecomposeNumberAndSuffix(
    absl::string_view input) {
  absl::string_view suffix = input;
  while (!suffix.empty() && IsNumber(suffix.front())) {
    suffix.remove_prefix(1);
  }
  return std::make_pair(input.substr(0, input.size() - suffix.size()), suffix);
}

// <prefix, number>
std::pair<absl::string_view, absl::string_view> DecomposePrefixAndNumber(
    absl::string_view input) {
  absl::string_view prefix = input;
  while (!prefix.empty() && IsNumber(prefix.back())) {
    prefix.remove_suffix(1);
  }
  return std::make_pair(prefix, input.substr(prefix.size()));
}

void NormalizeHistorySegments(Segments* segments) {
  for (Segment& segment : segments->history_segments()) {
    if (segment.candidates_size() == 0) {
      continue;
    }

    Candidate* c = segment.mutable_candidate(0);
    const size_t original_key_size = c->key.size();
    const size_t original_value_size = c->value.size();
    const size_t original_content_key_size = c->content_key.size();
    const size_t original_content_value_size = c->content_value.size();
    absl::string_view history_key =
        (c->key.size() > segment.key().size()) ? c->key : segment.key();
    const std::string value = c->value;
    const std::string content_value = c->content_value;
    const std::string content_key = c->content_key;
    std::string key =
        japanese_util::FullWidthAsciiToHalfWidthAscii(history_key);
    c->value = japanese_util::FullWidthAsciiToHalfWidthAscii(value);
    c->content_value =
        japanese_util::FullWidthAsciiToHalfWidthAscii(content_value);
    c->content_key = japanese_util::FullWidthAsciiToHalfWidthAscii(content_key);
    c->key = key;
    segment.set_key(key);

    // Ad-hoc rewrite for Numbers
    // Since number candidate is generative, i.e., any number can be
    // written by users, we normalize the value here. normalzied number
    // is used for the ranking tweaking based on history
    if (key.size() > 1 && key == c->value && key == c->content_value &&
        key == c->key && key == c->content_key &&
        Util::GetScriptType(key) == Util::NUMBER && IsNumber(key.back())) {
      key = key.back();  // use the last digit only
      segment.set_key(key);
      c->value = key;
      c->content_value = key;
      c->content_key = key;
    }
    if (c->key.size() != original_key_size ||
        c->value.size() != original_value_size ||
        c->content_key.size() != original_content_key_size ||
        c->content_value.size() != original_content_value_size) {
      c->inner_segment_boundary.clear();
    }
  }
}

// Returns the vector of the inner segment's key.
std::vector<absl::string_view> GetBoundaryInfo(const Candidate& c) {
  std::vector<absl::string_view> ret;
  for (const auto& iter : c.inner_segments()) {
    ret.emplace_back(iter.GetKey());
  }
  return ret;
}

// Input is a list of FIRST_INNER_SEGMENT candidate, which is the first segment
// of each n-best path.
// Basic idea is that we can filter a candidate when we already added the
// candidate with the same key and there is a cost gap
//
// Example:
//   segment key: "わたしのなまえは"
//   candidates: {{"わたしの", "私の"}, {"わたしの", "渡しの"}, {"わたし",
//   "渡し"}}
// Here,"渡しの" will be filtered if there is a cost gap from "私の"
class FirstInnerSegmentCandidateChecker {
 public:
  explicit FirstInnerSegmentCandidateChecker(const Segment& target_segment,
                                             int cost_max_diff)
      : target_segment_(target_segment), cost_max_diff_(cost_max_diff) {}

  bool IsGoodCandidate(const Candidate& c) {
    if (c.key.size() != target_segment_.key().size() &&
        IsPrefixAdded(c.value)) {
      // Filter a candidate if its prefix is already added unless it is the
      // single segment candidate.
      return false;
    }

    if (min_cost_.has_value() && c.cost - *min_cost_ > cost_max_diff_) {
      return false;
    }

    return true;
  }

  void AddEntry(const Candidate& c) {
    constexpr bool kPlaceholderValue = true;
    trie_.AddEntry(c.value, kPlaceholderValue);

    if (Util::ContainsScriptType(c.value, Util::KANJI)) {
      // Do not use non-kanji entry's cost. Sometimes it is too small.
      if (!min_cost_.has_value()) {
        min_cost_ = c.cost;
      } else {
        *min_cost_ = std::min(*min_cost_, c.cost);
      }
    }
  }

 private:
  // Returns true if the prefix of value has already added
  bool IsPrefixAdded(absl::string_view value) const {
    bool data;
    size_t key_length;
    return trie_.LongestMatch(value, &data, &key_length);
  }

  const Segment& target_segment_;
  int cost_max_diff_;
  std::optional<int> min_cost_;
  Trie<bool> trie_;
};

}  // namespace

ImmutableConverter::ImmutableConverter(const engine::Modules& modules)
    : dictionary_(modules.GetDictionary()),
      user_dictionary_(modules.GetUserDictionary()),
      connector_(modules.GetConnector()),
      segmenter_(modules.GetSegmenter()),
      pos_matcher_(modules.GetPosMatcher()),
      pos_group_(modules.GetPosGroup()),
      suggestion_filter_(modules.GetSuggestionFilter()),
      first_name_id_(pos_matcher_.GetFirstNameId()),
      last_name_id_(pos_matcher_.GetLastNameId()),
      number_id_(pos_matcher_.GetNumberId()),
      kanji_number_id_(pos_matcher_.GetKanjiNumberId()),
      unknown_id_(pos_matcher_.GetUnknownId()),
      last_to_first_name_transition_cost_(
          connector_.GetTransitionCost(last_name_id_, first_name_id_)) {}

void ImmutableConverter::InsertDummyCandidates(Segment* segment,
                                               size_t expand_size) const {
  const Candidate* top_candidate =
      segment->candidates_size() == 0 ? nullptr : segment->mutable_candidate(0);
  const Candidate* last_candidate =
      segment->candidates_size() == 0
          ? nullptr
          : segment->mutable_candidate(segment->candidates_size() - 1);

  // Insert a dummy candidate whose content_value is katakana.
  // If functional_key() is empty, no need to make a dummy candidate.
  if (segment->candidates_size() > 0 &&
      segment->candidates_size() < expand_size &&
      !segment->candidate(0).functional_key().empty() &&
      Util::GetScriptType(segment->candidate(0).content_key) ==
          Util::HIRAGANA) {
    // Use last_candidate as a reference of cost.
    // Use top_candidate as a refarence of lid/rid and key/value.
    DCHECK(top_candidate);
    DCHECK(last_candidate);
    Candidate* new_candidate = segment->add_candidate();
    DCHECK(new_candidate);

    *new_candidate = *top_candidate;
    new_candidate->content_value =
        japanese_util::HiraganaToKatakana(segment->candidate(0).content_key);
    new_candidate->value.clear();
    absl::StrAppend(&new_candidate->value, new_candidate->content_value,
                    top_candidate->functional_value());
    new_candidate->cost = last_candidate->cost + 1;
    new_candidate->wcost = last_candidate->wcost + 1;
    new_candidate->structure_cost = last_candidate->structure_cost + 1;
    new_candidate->attributes = 0;
    // We cannot copy inner_segment_boundary; see b/8109381.
    new_candidate->inner_segment_boundary.clear();
    last_candidate = new_candidate;
  }

  // Insert a dummy hiragana candidate.
  if (segment->candidates_size() == 0 ||
      (segment->candidates_size() < expand_size &&
       Util::GetScriptType(segment->key()) == Util::HIRAGANA)) {
    Candidate* new_candidate = segment->add_candidate();
    DCHECK(new_candidate);

    if (last_candidate != nullptr) {
      *new_candidate = *last_candidate;
      // We cannot copy inner_segment_boundary; see b/8109381.
      new_candidate->inner_segment_boundary.clear();
    }
    new_candidate->key = segment->key();
    new_candidate->value = segment->key();
    new_candidate->content_key = segment->key();
    new_candidate->content_value = segment->key();
    if (last_candidate != nullptr) {
      new_candidate->cost = last_candidate->cost + 1;
      new_candidate->wcost = last_candidate->wcost + 1;
      new_candidate->structure_cost = last_candidate->structure_cost + 1;
    }
    new_candidate->attributes = 0;
    last_candidate = new_candidate;
    // One character hiragana/katakana will cause side effect.
    // Type "し" and choose "シ". After that, "しました" will become "シました".
    if (Util::CharsLen(new_candidate->key) <= 1) {
      new_candidate->attributes |= Attribute::CONTEXT_SENSITIVE;
    }
  }

  // Insert a dummy katakana candidate.
  std::string katakana_value =
      japanese_util::HiraganaToKatakana(segment->key());
  if (segment->candidates_size() > 0 &&
      segment->candidates_size() < expand_size &&
      Util::GetScriptType(katakana_value) == Util::KATAKANA) {
    Candidate* new_candidate = segment->add_candidate();
    DCHECK(new_candidate);
    DCHECK(last_candidate);
    new_candidate->key = segment->key();
    new_candidate->value = katakana_value;
    new_candidate->content_key = segment->key();
    new_candidate->content_value = katakana_value;
    new_candidate->cost = last_candidate->cost + 1;
    new_candidate->wcost = last_candidate->wcost + 1;
    new_candidate->structure_cost = last_candidate->structure_cost + 1;
    new_candidate->lid = last_candidate->lid;
    new_candidate->rid = last_candidate->rid;
    if (Util::CharsLen(new_candidate->key) <= 1) {
      new_candidate->attributes |= Attribute::CONTEXT_SENSITIVE;
    }
  }

  DCHECK_GT(segment->candidates_size(), 0);
}

void ImmutableConverter::ApplyResegmentRules(size_t pos,
                                             Lattice* lattice) const {
  if (ResegmentArabicNumberAndSuffix(pos, lattice)) {
    MOZC_VLOG(1) << "ResegmentArabicNumberAndSuffix returned true";
    return;
  }

  if (ResegmentPrefixAndArabicNumber(pos, lattice)) {
    MOZC_VLOG(1) << "ResegmentArabicNumberAndSuffix returned true";
    return;
  }

  if (ResegmentPersonalName(pos, lattice)) {
    MOZC_VLOG(1) << "ResegmentPersonalName returned true";
    return;
  }
}

// Currently, only arabic_number + suffix patterns are resegmented
// TODO(taku): consider kanji number into consideration
bool ImmutableConverter::ResegmentArabicNumberAndSuffix(
    size_t pos, Lattice* lattice) const {
  ScopedLatticeNodeInserter inserter(lattice);

  for (const Node* compound_node : lattice->begin_nodes(pos)) {
    if (!compound_node->value.empty() && !compound_node->key.empty() &&
        pos_matcher_.IsNumber(compound_node->lid) &&
        !pos_matcher_.IsNumber(compound_node->rid) &&
        IsNumber(compound_node->value.front()) &&
        IsNumber(compound_node->key.front())) {
      auto [number_value, suffix_value] =
          DecomposeNumberAndSuffix(compound_node->value);
      auto [number_key, suffix_key] =
          DecomposeNumberAndSuffix(compound_node->key);

      if (suffix_value.empty() || suffix_key.empty()) {
        continue;
      }

      // not compatible
      if (number_value != number_key) {
        LOG(WARNING) << "Incompatible key/value number pair";
        continue;
      }

      // do -1 so that resegmented nodes are boosted
      // over compound node.
      const int32_t wcost = std::max(compound_node->wcost / 2 - 1, 0);

      Node* absl_nonnull number_node = lattice->NewNode();
      number_node->key = number_key;
      number_node->value = number_value;
      number_node->lid = compound_node->lid;
      number_node->rid = 0;  // 0 to 0 transition cost is 0
      number_node->wcost = wcost;
      number_node->node_type = Node::NOR_NODE;

      // insert number into the lattice
      inserter.Insert(pos, number_node);

      Node* absl_nonnull suffix_node = lattice->NewNode();
      suffix_node->key = suffix_key;
      suffix_node->value = suffix_value;
      suffix_node->lid = 0;
      suffix_node->rid = compound_node->rid;
      suffix_node->wcost = wcost;
      suffix_node->node_type = Node::NOR_NODE;

      suffix_node->constrained_prev = number_node;

      // insert suffix into the lattice
      inserter.Insert(pos + number_node->key.size(), suffix_node);
      MOZC_VLOG(1) << "Resegmented: " << compound_node->value << " "
                   << number_node->value << " " << suffix_node->value;
    }
  }

  return inserter.IsInserted();
}

bool ImmutableConverter::ResegmentPrefixAndArabicNumber(
    size_t pos, Lattice* lattice) const {
  ScopedLatticeNodeInserter inserter(lattice);

  for (const Node* compound_node : lattice->begin_nodes(pos)) {
    // Unlike ResegmentArabicNumberAndSuffix, we don't
    // check POS as words ending with Arabic numbers are pretty rare.
    if (compound_node->value.size() > 1 && compound_node->key.size() > 1 &&
        !IsNumber(compound_node->value.front()) &&
        !IsNumber(compound_node->key.front()) &&
        IsNumber(compound_node->value.back()) &&
        IsNumber(compound_node->key.back())) {
      auto [prefix_value, number_value] =
          DecomposePrefixAndNumber(compound_node->value);
      auto [prefix_key, number_key] =
          DecomposePrefixAndNumber(compound_node->key);

      if (prefix_value.empty() || prefix_key.empty()) {
        continue;
      }

      // not compatible
      if (number_value != number_key) {
        LOG(WARNING) << "Incompatible key/value number pair";
        continue;
      }

      // do -1 so that resegmented nodes are boosted
      // over compound node.
      const int32_t wcost = std::max(compound_node->wcost / 2 - 1, 0);

      Node* absl_nonnull prefix_node = lattice->NewNode();
      prefix_node->key = prefix_key;
      prefix_node->value = prefix_value;
      prefix_node->lid = compound_node->lid;
      prefix_node->rid = 0;  // 0 to 0 transition cost is 0
      prefix_node->wcost = wcost;
      prefix_node->node_type = Node::NOR_NODE;

      // insert number into the lattice
      inserter.Insert(pos, prefix_node);

      Node* absl_nonnull number_node = lattice->NewNode();
      number_node->key = number_key;
      number_node->value = number_value;
      number_node->lid = 0;
      number_node->rid = compound_node->rid;
      number_node->wcost = wcost;
      number_node->node_type = Node::NOR_NODE;

      number_node->constrained_prev = prefix_node;

      // insert number into the lattice
      inserter.Insert(pos + prefix_node->key.size(), number_node);
      MOZC_VLOG(1) << "Resegmented: " << compound_node->value << " "
                   << prefix_node->value << " " << number_node->value;
    }
  }

  return inserter.IsInserted();
}

bool ImmutableConverter::ResegmentPersonalName(size_t pos,
                                               Lattice* lattice) const {
  ScopedLatticeNodeInserter inserter(lattice);

  // find a combination of last_name and first_name, e.g. "田中麗奈".
  for (const Node* compound_node : lattice->begin_nodes(pos)) {
    // left word is last name and right word is first name
    if (compound_node->lid != last_name_id_ ||
        compound_node->rid != first_name_id_) {
      continue;
    }

    const size_t len = Util::CharsLen(compound_node->value);

    // Don't resegment one-word last_name/first_name like 林健,
    // as it would deliver side effect.
    if (len <= 2) {
      continue;
    }

    // Don't resegment if the value is katakana
    if (Util::GetScriptType(compound_node->value) == Util::KATAKANA) {
      continue;
    }

    // Do constrained Viterbi search inside the compound "田中麗奈".
    // Constraints:
    // 1. Concats of last_name and first_name should be "田中麗奈"
    // 2. consisting of two words (last_name and first_name)
    // 3. Segment-boundary exist between the two words.
    // 4.a Either (a) POS of lnode is last_name or (b) POS of rnode is fist_name
    //     (len >= 4)
    // 4.b Both (a) POS of lnode is last_name and (b) POS of rnode is fist_name
    //     (len == 3)
    const Node* best_last_name_node = nullptr;
    const Node* best_first_name_node = nullptr;
    int best_cost = 0x7FFFFFFF;
    for (const Node* lnode : lattice->begin_nodes(pos)) {
      // lnode(last_name) is a prefix of compound, Constraint 1.
      if (compound_node->value.size() > lnode->value.size() &&
          compound_node->key.size() > lnode->key.size() &&
          compound_node->value.starts_with(lnode->value)) {
        // rnode(first_name) is a suffix of compound, Constraint 1.
        for (const Node* rnode :
             lattice->begin_nodes(pos + lnode->key.size())) {
          if ((lnode->value.size() + rnode->value.size()) ==
                  compound_node->value.size() &&
              (lnode->value + rnode->value) == compound_node->value &&
              segmenter_.IsBoundary(*lnode, *rnode, false)) {  // Constraint 3.
            const int32_t cost = lnode->wcost + GetCost(lnode, rnode);
            if (cost < best_cost) {  // choose the smallest ones
              best_last_name_node = lnode;
              best_first_name_node = rnode;
              best_cost = cost;
            }
          }
        }
      }
    }

    // No valid first/last names are found
    if (best_first_name_node == nullptr || best_last_name_node == nullptr) {
      continue;
    }

    // Constraint 4.a
    if (len >= 4 && (best_last_name_node->lid != last_name_id_ &&
                     best_first_name_node->rid != first_name_id_)) {
      continue;
    }

    // Constraint 4.b
    if (len == 3 && (best_last_name_node->lid != last_name_id_ ||
                     best_first_name_node->rid != first_name_id_)) {
      continue;
    }

    // Insert LastName and FirstName as independent nodes.
    // Duplications will be removed in nbest enumerations.
    // word costs are calculated from compound node by assuming that
    // transition cost is 0.
    //
    // last_name_cost + transition_cost + first_name_cost == compound_cost
    // last_name_cost == first_name_cost
    // i.e.,
    // last_name_cost = first_name_cost =
    // (compound_cost - transition_cost) / 2;
    // do -1 so that resegmented nodes are boosted over compound node.
    const int32_t wcost = std::max(
        (compound_node->wcost - last_to_first_name_transition_cost_) / 2 - 1,
        0);

    Node* absl_nonnull last_name_node = lattice->NewNode();
    last_name_node->key = best_last_name_node->key;
    last_name_node->value = best_last_name_node->value;
    last_name_node->lid = compound_node->lid;
    last_name_node->rid = last_name_id_;
    last_name_node->wcost = wcost;
    last_name_node->node_type = Node::NOR_NODE;

    // insert last_name into the lattice
    inserter.Insert(pos, last_name_node);

    Node* absl_nonnull first_name_node = lattice->NewNode();
    first_name_node->key = best_first_name_node->key;
    first_name_node->value = best_first_name_node->value;
    first_name_node->lid = first_name_id_;
    first_name_node->rid = compound_node->rid;
    first_name_node->wcost = wcost;
    first_name_node->node_type = Node::NOR_NODE;

    first_name_node->constrained_prev = last_name_node;

    // insert first_name into the lattice
    inserter.Insert(pos + last_name_node->key.size(), first_name_node);

    MOZC_VLOG(2) << "Resegmented: " << compound_node->value << " "
                 << last_name_node->value << " " << first_name_node->value;
  }

  return inserter.IsInserted();
}

std::vector<Node*> ImmutableConverter::Lookup(int begin_pos,
                                              const ConversionOptions& options,
                                              bool is_reverse,
                                              Lattice* lattice) const {
  absl::string_view key = lattice->key();
  const absl::string_view key_substr =
      key.substr(std::min<int>(begin_pos, key.size()));

  BaseNodeListBuilder builder(lattice->node_allocator(), kMaxNodesSize);
  if (is_reverse) {
    dictionary_.LookupReverse(key_substr, options, &builder);
  } else {
    dictionary_.LookupPrefix(key_substr, options, &builder);
  }
  AddCharacterTypeBasedNodes(key_substr, lattice, &builder);

  return builder.result();
}

void ImmutableConverter::AddCharacterTypeBasedNodes(
    absl::string_view key_substr, Lattice* lattice,
    BaseNodeListBuilder* builder) const {
  const Utf8AsChars32 utf8_as_chars32(key_substr);
  Utf8AsChars32::const_iterator it = utf8_as_chars32.begin();
  DCHECK_NE(it, utf8_as_chars32.end());
  const char32_t codepoint = it.char32();

  const Util::ScriptType first_script_type = Util::GetScriptType(codepoint);
  const Util::FormType first_form_type = Util::GetFormType(codepoint);

  // Add 1 character node. It can be either UnknownId or NumberId.
  {
    Node* absl_nonnull new_node = lattice->NewNode();
    if (first_script_type == Util::NUMBER) {
      new_node->lid = number_id_;
      new_node->rid = number_id_;
    } else {
      new_node->lid = unknown_id_;
      new_node->rid = unknown_id_;
    }

    new_node->wcost = kMaxCost;
    new_node->value.assign(it.view());
    new_node->key.assign(it.view());
    new_node->node_type = Node::NOR_NODE;
    builder->AppendToResult(new_node);

    if (first_script_type == Util::NUMBER) {
      new_node->wcost = kDefaultNumberCost;
      return;
    }

    if (first_script_type != Util::ALPHABET &&
        first_script_type != Util::KATAKANA) {
      return;
    }
  }  // scope out |new_node|

  // group by same char type
  int num_char = 1;
  DCHECK_NE(it, utf8_as_chars32.end());
  for (++it; it != utf8_as_chars32.end(); ++it, ++num_char) {
    const char32_t next_codepoint = it.char32();
    if (first_script_type != Util::GetScriptType(next_codepoint) ||
        first_form_type != Util::GetFormType(next_codepoint)) {
      break;
    }
  }

  if (num_char > 1) {
    Node* absl_nonnull new_node = lattice->NewNode();
    if (first_script_type == Util::NUMBER) {
      new_node->lid = number_id_;
      new_node->rid = number_id_;
    } else {
      new_node->lid = unknown_id_;
      new_node->rid = unknown_id_;
    }
    new_node->wcost = kMaxCost / 2;
    const absl::string_view key_substr_up_to_it =
        key_substr.substr(0, it.to_address() - key_substr.data());
    new_node->value.assign(key_substr_up_to_it);
    new_node->key.assign(key_substr_up_to_it);
    new_node->node_type = Node::NOR_NODE;
    builder->AppendToResult(new_node);
  }
}

namespace {

enum class NumTokType : uint8_t {
  kStop,
  kUnit,
  kSmallDigit,
  kBigDigit,
  kUnitAndBigDigit,
  kUnitAndStop,
};

struct NumTokEntry {
  NumTokType type = NumTokType::kStop;
  int number = 0;
  int digit = 1;
  absl::string_view digit_str;
  absl::string_view kanji;
  size_t first_byte_len = 0;
};

struct CompoundNumberCandidate {
  size_t byte_len = 0;
  std::string value;
  bool is_kanji = false;
  int32_t wcost = 0;
};

const Trie<NumTokEntry>& GetCompoundNumberTrie() {
  static const absl::NoDestructor<Trie<NumTokEntry>> kTrie([]() {
    Trie<NumTokEntry> t;
    auto add_unit = [&](absl::string_view k, int n, absl::string_view kanji) {
      t.AddEntry(k, NumTokEntry{NumTokType::kUnit, n, 1, "", kanji, 0});
    };
    add_unit("ぜろ", 0, "〇");
    add_unit("いち", 1, "一");
    add_unit("いっ", 1, "一");
    add_unit("に", 2, "二");
    add_unit("さん", 3, "三");
    add_unit("し", 4, "四");
    add_unit("よん", 4, "四");
    add_unit("よ", 4, "四");
    add_unit("ご", 5, "五");
    add_unit("ろく", 6, "六");
    add_unit("ろっ", 6, "六");
    add_unit("なな", 7, "七");
    add_unit("しち", 7, "七");
    add_unit("はち", 8, "八");
    add_unit("はっ", 8, "八");
    add_unit("きゅう", 9, "九");
    add_unit("きゅー", 9, "九");
    add_unit("く", 9, "九");

    auto add_small = [&](absl::string_view k, int n, int d,
                         absl::string_view kanji) {
      t.AddEntry(k, NumTokEntry{NumTokType::kSmallDigit, n, d, "", kanji, 0});
    };
    for (absl::string_view k : {"じゅう", "じゅー", "じゅっ", "じっ"}) {
      add_small(k, 10, 2, "十");
    }
    for (absl::string_view k :
         {"ひゃく", "ひゃっ", "びゃく", "びゃっ", "ぴゃく", "ぴゃっ"}) {
      add_small(k, 100, 3, "百");
    }
    for (absl::string_view k : {"せん", "ぜん"}) {
      add_small(k, 1000, 4, "千");
    }

    auto add_big = [&](absl::string_view k, int d, absl::string_view s) {
      t.AddEntry(k, NumTokEntry{NumTokType::kBigDigit, 0, d, s, s, 0});
    };
    add_big("まん", 5, "万");
    add_big("おく", 9, "億");
    add_big("おっ", 9, "億");
    add_big("ちょう", 13, "兆");
    add_big("けい", 17, "京");
    add_big("がい", 21, "垓");

    // Special disambiguations matching NumberDecoder / NumberNodes.kt.
    // "に" is 3 bytes in UTF-8, "さん" is 6 bytes in UTF-8.
    t.AddEntry("にちょう",
               NumTokEntry{NumTokType::kUnitAndBigDigit, 2, 13, "兆", "二", 3});
    t.AddEntry("にちょうめ",
               NumTokEntry{NumTokType::kUnitAndStop, 2, 1, "", "二", 3});
    t.AddEntry("にちゃん",
               NumTokEntry{NumTokType::kUnitAndStop, 2, 1, "", "二", 3});
    t.AddEntry("さんちーむ",
               NumTokEntry{NumTokType::kUnitAndStop, 3, 1, "", "三", 6});

    // Stop suffixes that overlap with number readings.
    for (absl::string_view k : {
             "にぎり", "にち", "にん", "しーしー", "しーと", "しーべると",
             "しあい", "しき", "しつ", "しな", "しゃ", "しゅ", "しょう",
             "しょく", "しりんぐ", "しん", "よう", "ごう", "くだり", "くち",
             "くみ", "くらす", "くろーな", "せんち", "せんと", "おくたーぶ",
             "ちょうめ",
         }) {
      t.AddEntry(k, NumTokEntry{NumTokType::kStop});
    }
    return t;
  }());
  return *kTrie;
}

bool IsValidNumberBoundary(absl::string_view last_token,
                           absl::string_view rest) {
  if (rest.empty()) return true;
  static constexpr absl::string_view kInvalidNext[] = {
      "ゃ", "ゅ", "ょ", "ぁ", "ぃ", "ぅ", "ぇ", "ぉ", "ゎ", "ー",
  };
  for (absl::string_view kana : kInvalidNext) {
    if (rest.starts_with(kana)) return false;
  }
  if ((last_token == "じゅう" || last_token == "じゅー") &&
      rest.starts_with("かい")) {
    // "10回" / "10階" requires sokuon ("じゅっかい" / "じっかい"), not
    // "じゅうかい" (which collides with "重解" / "十戒").
    return false;
  }
  if (rest.starts_with("っ")) {
    if (!(last_token == "よ" && rest.starts_with("っか"))) return false;
  }
  if (rest.starts_with("う")) {
    if (last_token == "ぜろ" || last_token == "よ" || last_token == "ご") {
      return false;
    }
  }
  return true;
}

struct CompoundNumberState {
  std::string num_str;
  std::string kanji;
  std::vector<absl::string_view> keys;
  int small_digit_num = -1;
  int small_digit = -1;
  int big_digit = -1;
  int digit_num = 0;

  bool IsValid() const {
    return !(small_digit_num == -1 && small_digit == -1 && big_digit == -1);
  }

  std::optional<std::string> Result() const {
    if (!IsValid()) return std::nullopt;
    const int small = std::max(small_digit_num, 0);
    if (small > 0) return absl::StrCat(num_str, small);
    if (!num_str.empty()) return num_str;
    if (small == 0) return std::string("0");
    return std::nullopt;
  }

  bool KeysOk() const {
    for (size_t i = 0; i < keys.size(); ++i) {
      const absl::string_view k = keys[i];
      const absl::string_view prev = (i > 0) ? keys[i - 1] : "";
      const absl::string_view next = (i + 1 < keys.size()) ? keys[i + 1] : "";
      if ((k == "よ" || k == "く" || k == "しち") && !next.empty()) {
        return false;
      }
      if (k == "し" &&
          !(next.empty() || next == "じゅう" || next == "じゅー" ||
            next == "じゅっ" || next == "じっ")) {
        return false;
      }
      if (!next.empty()) {
        if (k == "いっ") {
          if (next != "せん" && next != "ちょう" && next != "けい") {
            return false;
          }
        } else if (k == "ろっ") {
          if (next != "ぴゃく" && next != "ぴゃっ" && next != "けい") {
            return false;
          }
        } else if (k == "はっ") {
          if (next != "ぴゃく" && next != "ぴゃっ" && next != "せん" &&
              next != "ちょう" && next != "けい") {
            return false;
          }
        } else if (k == "じゅっ" || k == "じっ" || k == "ひゃっ" ||
                   k == "びゃっ" || k == "ぴゃっ" || k == "おっ") {
          return false;
        }
      }
      if (k == "ひゃく" || k == "ひゃっ") {
        if (prev == "さん" || prev == "ろっ" || prev == "はっ") return false;
      } else if (k == "びゃく" || k == "びゃっ") {
        if (prev != "さん") return false;
      } else if (k == "ぴゃく" || k == "ぴゃっ") {
        if (prev != "ろっ" && prev != "はっ") return false;
      } else if (k == "せん") {
        if (prev == "さん") return false;
      } else if (k == "ぜん") {
        if (prev != "さん") return false;
      }
    }
    return true;
  }

  int32_t Cost() const {
    const int32_t base = 1000 * (1 + digit_num);
    const bool ends_with_sokuon = !keys.empty() && keys.back().ends_with("っ");
    return ends_with_sokuon ? std::max<int32_t>(base, 4000) : base;
  }

  bool HandleUnit(absl::string_view key, const NumTokEntry& e) {
    if (IsValid() && e.number == 0) return false;
    if (small_digit_num == 0 ||
        (small_digit_num != -1 && small_digit_num % 10 != 0)) {
      return false;
    }
    small_digit_num =
        (small_digit_num == -1) ? e.number : (small_digit_num + e.number);
    keys.push_back(key);
    kanji.append(e.kanji);
    digit_num = std::max(digit_num, 1);
    return true;
  }

  bool HandleSmallDigit(absl::string_view key, const NumTokEntry& e) {
    if (small_digit > 1 && e.digit >= small_digit) return false;
    if (small_digit_num == 0) return false;
    small_digit_num = (small_digit_num == -1)
                          ? e.number
                          : ((small_digit_num / 10) * 10 +
                             std::max(1, small_digit_num % 10) * e.number);
    small_digit = e.digit;
    keys.push_back(key);
    kanji.append(e.kanji);
    digit_num = std::max(digit_num, e.digit);
    return true;
  }

  bool HandleBigDigit(absl::string_view key, const NumTokEntry& e) {
    if (big_digit > 0 && e.digit >= big_digit) return false;
    if (small_digit_num == -1 || small_digit_num == 0) return false;
    const std::string small_str = std::to_string(small_digit_num);
    absl::StrAppend(&num_str, small_str, e.digit_str);
    digit_num =
        std::max(digit_num, e.digit + static_cast<int>(small_str.size()) - 1);
    small_digit_num = -1;
    small_digit = -1;
    big_digit = e.digit;
    keys.push_back(key);
    kanji.append(e.digit_str);
    return true;
  }
};

// Converts a mixed big-digit arabic string like "1万2000" to a plain decimal
// string "12000" if its total value fits within 6 decimal digits (<= 999999).
std::optional<std::string> ExpandSmallBigDigitToPlain(
    absl::string_view decoded) {
  // Only values with "万" (10^4) can produce <= 6 digits (up to 99万9999).
  const size_t man_pos = decoded.find("万");
  if (man_pos == absl::string_view::npos) return std::nullopt;
  // Reject if any larger big-digit unit is present.
  for (absl::string_view unit : {"億", "兆", "京", "垓"}) {
    if (decoded.find(unit) != absl::string_view::npos) return std::nullopt;
  }
  const absl::string_view hi_part = decoded.substr(0, man_pos);
  const absl::string_view lo_part = decoded.substr(man_pos + 3);
  int64_t hi = 0;
  int64_t lo = 0;
  if (!absl::SimpleAtoi(hi_part, &hi) || hi <= 0 || hi > 99) {
    return std::nullopt;
  }
  if (!lo_part.empty()) {
    if (!absl::SimpleAtoi(lo_part, &lo) || lo < 0 || lo >= 10000) {
      return std::nullopt;
    }
  }
  const int64_t val = hi * 10000 + lo;
  std::string plain = std::to_string(val);
  if (plain.size() > 6 || plain == decoded) return std::nullopt;
  return plain;
}

std::vector<CompoundNumberCandidate> DecodeCompoundNumbers(
    absl::string_view key_substr) {
  std::vector<CompoundNumberCandidate> out;
  if (key_substr.empty()) return out;
  const Trie<NumTokEntry>& trie = GetCompoundNumberTrie();

  CompoundNumberState state;
  auto emit = [&](size_t end_pos) {
    // Emit compound numerals (>= 2 tokens) and multi-digit single-token units
    // ("じゅう" -> 10, "ひゃく" -> 100, "せん" -> 1000) to match Jasmine's
    // NumberNodes.kt training lattice; single-digit tokens remain handled by
    // the system dictionary.
    if (state.keys.size() < 2 && state.digit_num < 2) return;
    if (!state.KeysOk()) return;
    if (!IsValidNumberBoundary(state.keys.back(), key_substr.substr(end_pos))) {
      return;
    }
    const std::optional<std::string> decoded = state.Result();
    if (!decoded.has_value()) return;
    const int32_t cost = state.Cost();
    out.push_back(CompoundNumberCandidate{end_pos, *decoded, false, cost});
    if (auto plain = ExpandSmallBigDigitToPlain(*decoded); plain.has_value()) {
      out.push_back(CompoundNumberCandidate{end_pos, *plain, false, cost});
    }
    out.push_back(CompoundNumberCandidate{end_pos, state.kanji, true, cost});
  };

  size_t at = 0;
  while (at < key_substr.size()) {
    NumTokEntry entry;
    size_t key_len = 0;
    if (!trie.LongestMatch(key_substr.substr(at), &entry, &key_len)) {
      break;
    }
    const absl::string_view matched = key_substr.substr(at, key_len);
    bool ok = false;
    switch (entry.type) {
      case NumTokType::kStop:
        ok = false;
        break;
      case NumTokType::kUnit:
        ok = state.HandleUnit(matched, entry);
        break;
      case NumTokType::kSmallDigit:
        ok = state.HandleSmallDigit(matched, entry);
        break;
      case NumTokType::kBigDigit:
        ok = state.HandleBigDigit(matched, entry);
        break;
      case NumTokType::kUnitAndBigDigit:
        ok = state.HandleUnit(matched.substr(0, entry.first_byte_len), entry) &&
             state.HandleBigDigit(matched.substr(entry.first_byte_len), entry);
        break;
      case NumTokType::kUnitAndStop:
        if (state.HandleUnit(matched.substr(0, entry.first_byte_len), entry)) {
          emit(at + entry.first_byte_len);
        }
        ok = false;
        break;
    }
    if (!ok) break;
    at += key_len;
    emit(at);
  }
  return out;
}

}  // namespace

void ImmutableConverter::AddCompoundNumberNodes(
    absl::string_view key_substr, Lattice* lattice,
    std::vector<Node*>* rnodes) const {
  const std::vector<CompoundNumberCandidate> cands =
      DecodeCompoundNumbers(key_substr);
  if (cands.empty()) return;

  for (const CompoundNumberCandidate& cand : cands) {
    const absl::string_view node_key = key_substr.substr(0, cand.byte_len);
    const uint16_t pos_id = cand.is_kanji ? kanji_number_id_ : number_id_;
    bool exists = false;
    for (const Node* existing : *rnodes) {
      if (existing->key == node_key && existing->value == cand.value &&
          existing->lid == pos_id && existing->rid == pos_id) {
        exists = true;
        break;
      }
    }
    if (exists) continue;
    Node* absl_nonnull new_node = lattice->NewNode();
    new_node->key.assign(node_key);
    new_node->value = cand.value;
    new_node->lid = pos_id;
    new_node->rid = pos_id;
    new_node->wcost = cand.wcost;
    new_node->node_type = Node::NOR_NODE;
    rnodes->push_back(new_node);
  }
}

namespace {

// Reasonably big cost. Cannot use INT_MAX because a new cost will be
// calculated based on kVeryBigCost.
constexpr int kVeryBigCost = (INT_MAX >> 2);

// Runs viterbi algorithm at position |pos|.
// |right_boundary| is the boundary of the current segment.
template <typename TConnector>
inline void ViterbiInternal(TConnector& conn, size_t pos, size_t right_boundary,
                            Lattice* lattice) {
  for (Node* rnode : lattice->begin_nodes(pos)) {
    if (rnode->end_pos > right_boundary) {
      // Invalid rnode.
      rnode->prev = nullptr;
      continue;
    }

    conn.ResetCacheIfNecessary(rnode->lid);

    if (rnode->constrained_prev != nullptr) {
      // Constrained node.
      if (rnode->constrained_prev->prev == nullptr) {
        rnode->prev = nullptr;
      } else {
        rnode->prev = rnode->constrained_prev;
        rnode->cost = rnode->prev->cost + rnode->wcost +
                      conn.GetTransitionCost(rnode->prev->rid, rnode->lid);
      }
      continue;
    }

    // Find a valid node which connects to the rnode with minimum cost.
    int best_cost = kVeryBigCost;
    Node* best_node = nullptr;
    for (Node* lnode : lattice->end_nodes(pos)) {
      if (lnode->prev == nullptr) {
        // Invalid lnode.
        continue;
      }

      int cost = lnode->cost + conn.GetTransitionCost(lnode->rid, rnode->lid);
      if (cost < best_cost) {
        best_cost = cost;
        best_node = lnode;
      }
    }

    rnode->prev = best_node;
    rnode->cost = best_cost + rnode->wcost;
  }
}

}  // namespace

bool ImmutableConverter::Viterbi(const ConversionOptions& options,
                                 const Segments& segments,
                                 Lattice* lattice) const {
  absl::string_view key = lattice->key();

  // Process BOS.
  {
    Node* absl_nonnull bos_node = lattice->bos_node();

    const size_t right_boundary = segments.segment(0).key().size();
    for (Node* rnode : lattice->begin_nodes(0)) {
      if (rnode->end_pos > right_boundary) {
        // Invalid rnode.
        continue;
      }

      // Ensure no constraint.
      DCHECK(rnode->constrained_prev == nullptr);

      rnode->prev = bos_node;
      rnode->cost = bos_node->cost +
                    connector_.GetTransitionCost(bos_node->rid, rnode->lid) +
                    rnode->wcost;
    }
  }

  size_t left_boundary = 0;

  auto run_viterbi_loop = [&](auto& conn) {
    // Specialization for the first segment.
    // Don't run on the left boundary (the connection with BOS node),
    // because it is already run above.
    {
      const size_t right_boundary =
          left_boundary + segments.segment(0).key().size();
      for (size_t pos = left_boundary + 1; pos < right_boundary; ++pos) {
        ViterbiInternal(conn, pos, right_boundary, lattice);
      }
      left_boundary = right_boundary;
    }
    // The condition to break is in the loop.
    for (const Segment& segment : segments.all().drop(1)) {
      // Run Viterbi for each position the segment.
      const size_t right_boundary = left_boundary + segment.key().size();
      for (size_t pos = left_boundary; pos < right_boundary; ++pos) {
        ViterbiInternal(conn, pos, right_boundary, lattice);
      }
      left_boundary = right_boundary;
    }
  };

  if (options.particle_omission_transition_cost_bonus == 0) {
    CachingConnector<false> conn(connector_, 0, pos_matcher_);
    run_viterbi_loop(conn);
  } else {
    CachingConnector<true> conn(connector_,
                                options.particle_omission_transition_cost_bonus,
                                pos_matcher_);
    run_viterbi_loop(conn);
  }

  // Process EOS.
  {
    Node* absl_nonnull eos_node = lattice->eos_node();

    // Ensure only one eos node.
    DCHECK(eos_node);

    // No constrained prev.
    DCHECK(eos_node->constrained_prev == nullptr);

    left_boundary = key.size() - segments.all().back().key().size();
    // Find a valid node which connects to the rnode with minimum cost.
    int best_cost = kVeryBigCost;
    Node* best_node = nullptr;
    for (Node* lnode : lattice->end_nodes(key.size())) {
      if (lnode->prev == nullptr) {
        // Invalid lnode.
        continue;
      }

      int cost =
          lnode->cost + connector_.GetTransitionCost(lnode->rid, eos_node->lid);
      if (cost < best_cost) {
        best_cost = cost;
        best_node = lnode;
      }
    }

    eos_node->prev = best_node;
    eos_node->cost = best_cost + eos_node->wcost;
  }

  // Traverse the node from end to begin.
  Node* absl_nonnull node = lattice->eos_node();
  Node* prev = nullptr;
  while (node->prev != nullptr) {
    prev = node->prev;
    prev->next = node;
    node = prev;
  }

  if (lattice->bos_node() != prev) {
    LOG(WARNING) << "cannot make lattice";
    return false;
  }

  return true;
}

struct ImmutableConverter::JasmineConversionHints {
  struct DecisionNodes {
    size_t begin_pos = 0;
    // Candidate nodes sorted by Jasmine reranker preference (descending score).
    std::vector<const Node*> ranked_nodes;
  };

  std::vector<DecisionNodes> decisions;
  // 1-edit N-best paths (excluding rank 1) as sequences of lattice nodes.
  std::vector<std::vector<const Node*>> alt_paths;
};

namespace {

bool ShouldStripJasminePenalty() {
  static const bool kStripPenalty = []() {
    const char* v = std::getenv("JASMINE_KEEP_PENALTY");
    return v == nullptr || v[0] != '1';
  }();
  return kStripPenalty;
}

std::string BuildJasmineLeftContext(const Segments& segments) {
  std::string left_context;
  const absl::string_view prec = segments.preceding_text();
  const std::string hist = segments.history_value();
  if (!prec.empty()) {
    left_context.assign(prec.data(), prec.size());
    if (!hist.empty() && !absl::EndsWith(left_context, hist)) {
      left_context.append(hist);
    }
  } else {
    left_context = hist;
  }
  return left_context;
}

bool BuildByteToUtf16Map(absl::string_view slice_key,
                         std::vector<int32_t>* byte_to_utf16,
                         int32_t* utf16_len) {
  byte_to_utf16->assign(slice_key.size() + 1, -1);
  int32_t utf16_pos = 0;
  size_t i = 0;
  while (i < slice_key.size()) {
    (*byte_to_utf16)[i] = utf16_pos;
    const uint8_t b0 = static_cast<uint8_t>(slice_key[i]);
    uint32_t cp = b0;
    size_t step = 1;
    if ((b0 & 0x80u) == 0) {
      step = 1;
    } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < slice_key.size()) {
      cp = ((b0 & 0x1Fu) << 6) |
           (static_cast<uint8_t>(slice_key[i + 1]) & 0x3Fu);
      step = 2;
    } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < slice_key.size()) {
      cp = ((b0 & 0x0Fu) << 12) |
           ((static_cast<uint8_t>(slice_key[i + 1]) & 0x3Fu) << 6) |
           (static_cast<uint8_t>(slice_key[i + 2]) & 0x3Fu);
      step = 3;
    } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < slice_key.size()) {
      cp = ((b0 & 0x07u) << 18) |
           ((static_cast<uint8_t>(slice_key[i + 1]) & 0x3Fu) << 12) |
           ((static_cast<uint8_t>(slice_key[i + 2]) & 0x3Fu) << 6) |
           (static_cast<uint8_t>(slice_key[i + 3]) & 0x3Fu);
      step = 4;
    }
    utf16_pos += (cp <= 0xFFFFu) ? 1 : 2;
    i += step;
  }
  (*byte_to_utf16)[slice_key.size()] = utf16_pos;
  *utf16_len = utf16_pos;
  return utf16_pos > 0 &&
         static_cast<size_t>(utf16_pos) <=
             jasmine::JasmineEngine::kMaxReadingCodePoints;
}

bool ValidateJasminePathCoverage(absl::Span<const int32_t> idx_path,
                                 absl::Span<Node* const> node_ptrs,
                                 size_t slice_begin, size_t slice_end) {
  if (idx_path.empty()) return false;
  size_t expected_pos = slice_begin;
  for (int32_t idx : idx_path) {
    if (idx < 0 || static_cast<size_t>(idx) >= node_ptrs.size()) return false;
    const Node* n = node_ptrs[static_cast<size_t>(idx)];
    if (n->begin_pos != expected_pos) return false;
    expected_pos = n->end_pos;
  }
  return expected_pos == slice_end;
}

bool IsBetweenAlphabetKeys(const Node& lnode, const Node& rnode) {
  if (lnode.key.empty() || rnode.key.empty()) return false;
  const unsigned char lc = static_cast<unsigned char>(lnode.key.back());
  const unsigned char rc = static_cast<unsigned char>(rnode.key.front());
  auto is_ascii_alpha = [](unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
  };
  return is_ascii_alpha(lc) && is_ascii_alpha(rc);
}

}  // namespace

void ImmutableConverter::PromoteJasmineSegmentCandidates(
    size_t seg_begin, size_t seg_end, const JasmineConversionHints& hints,
    Segment* segment) {
  if (segment == nullptr || segment->candidates_size() < 2) return;

  std::vector<std::string> preferred;
  absl::flat_hash_set<std::string> seen;
  seen.insert(segment->candidate(0).value);

  // 1. Single-word decision candidates matching the exact segment span.
  for (const auto& dp : hints.decisions) {
    if (dp.begin_pos != seg_begin) continue;
    for (const Node* n : dp.ranked_nodes) {
      if (n->begin_pos == seg_begin && n->end_pos == seg_end &&
          seen.insert(n->value).second) {
        preferred.push_back(n->value);
      }
    }
  }

  // 2. Multi-word sub-paths from 1-edit N-best paths matching [seg_begin,
  // seg_end].
  for (const auto& alt_path : hints.alt_paths) {
    for (size_t i = 0; i < alt_path.size(); ++i) {
      if (alt_path[i]->begin_pos != seg_begin) continue;
      std::string surf;
      for (size_t k = i; k < alt_path.size(); ++k) {
        surf.append(alt_path[k]->value);
        if (alt_path[k]->end_pos == seg_end) {
          if (seen.insert(surf).second) {
            preferred.push_back(std::move(surf));
          }
          break;
        }
        if (alt_path[k]->end_pos > seg_end) break;
      }
      break;
    }
  }

  if (preferred.empty()) return;

  size_t insert_pos = 1;
  for (const std::string& val : preferred) {
    if (insert_pos >= segment->candidates_size()) break;
    for (size_t idx = insert_pos; idx < segment->candidates_size(); ++idx) {
      if (segment->candidate(idx).value == val) {
        if (idx != insert_pos) {
          segment->move_candidate(idx, insert_pos);
        }
        ++insert_pos;
        break;
      }
    }
  }
}

void ImmutableConverter::FillJasmineInnerSegmentInfo(
    absl::Span<const Node* const> nodes, Candidate* candidate) const {
  if (nodes.empty() || candidate == nullptr) return;
  size_t key_len = nodes[0]->key.size();
  size_t value_len = nodes[0]->value.size();
  size_t content_key_len = key_len;
  size_t content_value_len = value_len;
  bool is_content_boundary = false;
  if (pos_matcher_.IsFunctional(nodes[0]->rid)) {
    is_content_boundary = true;
    content_key_len = 0;
    content_value_len = 0;
  }

  converter::InnerSegmentBoundaryBuilder builder;
  for (size_t i = 1; i < nodes.size(); ++i) {
    const Node* lnode = nodes[i - 1];
    const Node* rnode = nodes[i];
    constexpr bool kMultipleSegments = false;
    if (segmenter_.IsBoundary(*lnode, *rnode, kMultipleSegments)) {
      if (content_key_len == 0 || content_value_len == 0) {
        content_key_len = key_len;
        content_value_len = value_len;
      }
      builder.Add(key_len, value_len, content_key_len, content_value_len);
      key_len = 0;
      value_len = 0;
      content_key_len = 0;
      content_value_len = 0;
      is_content_boundary = false;
    }
    key_len += rnode->key.size();
    value_len += rnode->value.size();
    if (is_content_boundary) continue;
    if ((pos_matcher_.IsContentNoun(lnode->rid) ||
         pos_matcher_.IsPronoun(lnode->rid)) &&
        pos_matcher_.IsFunctional(rnode->lid)) {
      is_content_boundary = true;
    } else {
      content_key_len += rnode->key.size();
      content_value_len += rnode->value.size();
    }
  }
  if (content_key_len == 0 || content_value_len == 0) {
    content_key_len = key_len;
    content_value_len = value_len;
  }
  builder.Add(key_len, value_len, content_key_len, content_value_len);
  candidate->inner_segment_boundary =
      builder.Build(candidate->key, candidate->value);
}

void ImmutableConverter::BuildJasmineCandidateFromNodes(
    absl::Span<const Node* const> nodes, const Node* begin_node,
    const Node* end_node, bool fill_inner_segment,
    const ConversionOptions& options, Candidate* candidate) const {
  DCHECK(!nodes.empty());
  DCHECK(candidate != nullptr);

  std::optional<CachingConnector<true>> bonus_conn;
  if (options.particle_omission_transition_cost_bonus != 0) {
    bonus_conn.emplace(connector_,
                       options.particle_omission_transition_cost_bonus,
                       pos_matcher_);
  }
  auto trans_cost = [&](const Node& lnode, const Node& rnode) -> int {
    constexpr int kInvalidPenaltyCost = 100000;
    if (rnode.constrained_prev != nullptr && &lnode != rnode.constrained_prev) {
      return kInvalidPenaltyCost;
    }
    if (bonus_conn.has_value()) {
      bonus_conn->ResetCacheIfNecessary(rnode.lid);
      return bonus_conn->GetTransitionCost(lnode.rid, rnode.lid);
    }
    return connector_.GetTransitionCost(lnode.rid, rnode.lid);
  };

  int structure_cost = 0;
  int wcost = nodes.front()->wcost;
  for (size_t i = 1; i < nodes.size(); ++i) {
    const int trans = trans_cost(*nodes[i - 1], *nodes[i]);
    structure_cost += trans;
    wcost += trans + nodes[i]->wcost;
  }
  const int left_trans =
      (begin_node != nullptr) ? trans_cost(*begin_node, *nodes.front()) : 0;
  const int right_trans =
      (end_node != nullptr) ? trans_cost(*nodes.back(), *end_node) : 0;
  const int cost = left_trans + wcost + right_trans;

  candidate->Clear();
  candidate->lid = nodes.front()->lid;
  candidate->rid = nodes.back()->rid;
  candidate->cost = cost;
  candidate->structure_cost = structure_cost;
  candidate->wcost = wcost;

  bool is_functional = false;
  for (size_t i = 0; i < nodes.size(); ++i) {
    const Node* node = nodes[i];
    if (!is_functional && !pos_matcher_.IsFunctional(node->lid)) {
      absl::StrAppend(&candidate->content_key, node->key);
      absl::StrAppend(&candidate->content_value, node->value);
    } else {
      is_functional = true;
    }
    absl::StrAppend(&candidate->key, node->key);
    absl::StrAppend(&candidate->value, node->value);

    if (node->constrained_prev != nullptr ||
        (i + 1 < nodes.size() && nodes[i + 1]->constrained_prev == node)) {
      candidate->attributes |= Attribute::CONTEXT_SENSITIVE;
    }
    if (node->attributes & Node::SPELLING_CORRECTION) {
      candidate->attributes |= Attribute::SPELLING_CORRECTION;
    }
    if (node->attributes & Node::NO_VARIANTS_EXPANSION) {
      candidate->attributes |= Attribute::NO_VARIANTS_EXPANSION;
    }
    if (node->attributes & Node::USER_DICTIONARY) {
      candidate->attributes |= Attribute::USER_DICTIONARY;
    }
    if (node->attributes & Node::KEY_EXPANDED) {
      candidate->attributes |= Attribute::KEY_EXPANDED_IN_DICTIONARY;
    }
  }

  if (candidate->content_key.empty() || candidate->content_value.empty()) {
    candidate->content_key = candidate->key;
    candidate->content_value = candidate->value;
  }

  candidate->inner_segment_boundary.clear();
  if (fill_inner_segment) {
    FillJasmineInnerSegmentInfo(nodes, candidate);
  }
}

bool ImmutableConverter::TryApplyJasmineForPrediction(
    const ConversionOptions& options, Lattice* lattice,
    Segments* segments) const {
  const RequestType req_type = options.request_type;
  const bool is_pred_family =
      (req_type == RequestType::PREDICTION ||
       req_type == RequestType::SUGGESTION ||
       req_type == RequestType::PARTIAL_PREDICTION ||
       req_type == RequestType::PARTIAL_SUGGESTION);
  // Mobile auto_partial_suggestion mode falls back to the standard Mozc path.
  if (!is_pred_family || options.create_partial_candidates ||
      options.bos_id != 0 || lattice == nullptr || segments == nullptr ||
      segments->conversion_segments_size() != 1 ||
      segments->conversion_segment(0).segment_type() != Segment::FREE) {
    return false;
  }

  jasmine::JasmineEngine* engine = jasmine::JasmineEngine::Default();
  if (!engine->IsAvailable()) {
    return false;
  }

  size_t conv_begin = 0;
  for (const Segment& seg : segments->history_segments()) {
    conv_begin += seg.key().size();
  }
  const absl::string_view full_key = lattice->key();
  const size_t conv_end = full_key.size();
  if (conv_begin >= conv_end) {
    return false;
  }

  const absl::string_view conv_key =
      full_key.substr(conv_begin, conv_end - conv_begin);
  std::vector<int32_t> byte_to_utf16;
  int32_t utf16_pos = 0;
  if (!BuildByteToUtf16Map(conv_key, &byte_to_utf16, &utf16_pos)) {
    return false;
  }

  // Locate the boundary history node (or BOS) at conv_begin.
  Node* prev_his = lattice->bos_node();
  if (conv_begin > 0) {
    Node* chosen_his = nullptr;
    for (Node* n : lattice->end_nodes(conv_begin)) {
      if (n->node_type == Node::HIS_NODE) {
        if (chosen_his == nullptr || n->rid != 0) {
          chosen_his = n;
        }
      }
    }
    if (chosen_his == nullptr) return false;
    prev_his = chosen_his;
  }

  // Extract lattice words and check if any USER_DICTIONARY node exists.
  const bool strip_penalty = ShouldStripJasminePenalty();
  std::vector<jasmine::JasmineReranker::Word> words;
  std::vector<Node*> node_ptrs;
  words.reserve(conv_key.size() * 8);
  node_ptrs.reserve(conv_key.size() * 8);
  bool has_user_dict_node = false;

  for (size_t pos = conv_begin; pos < conv_end; ++pos) {
    for (Node* node : lattice->begin_nodes(pos)) {
      if (node->node_type != Node::NOR_NODE) continue;
      if (node->begin_pos < conv_begin || node->end_pos > conv_end ||
          node->begin_pos >= node->end_pos) {
        continue;
      }
      if (node->constrained_prev != nullptr &&
          node->constrained_prev != prev_his) {
        continue;
      }
      if (node->value.empty()) continue;
      if ((node->attributes & Node::USER_DICTIONARY) != 0) {
        has_user_dict_node = true;
      }

      const int32_t u_begin = byte_to_utf16[node->begin_pos - conv_begin];
      const int32_t u_end = byte_to_utf16[node->end_pos - conv_begin];
      if (u_begin < 0 || u_end <= u_begin) continue;

      int32_t wcost = node->wcost;
      if (strip_penalty) {
        if (!options.disable_prefix_penalty && node->begin_pos == conv_begin) {
          wcost -= segmenter_.GetPrefixPenalty(node->lid);
        }
        if (node->end_pos == conv_end) {
          wcost -= segmenter_.GetSuffixPenalty(node->rid);
        }
      }

      jasmine::JasmineReranker::Word w;
      w.start = u_begin;
      w.len = u_end - u_begin;
      w.surface = node->value;
      w.lid = node->lid;
      w.rid = node->rid;
      w.cost = wcost;
      words.push_back(std::move(w));
      node_ptrs.push_back(node);
    }
  }
  if (words.empty()) {
    return false;
  }

  // Fall back to NBestGenerator whenever a USER_DICTIONARY node is present in
  // the lattice so registered user words stay reachable even when they are not
  // on the Viterbi best path (e.g., ranked 2..N).
  if (has_user_dict_node) {
    return false;
  }

  const size_t expand_size =
      std::clamp<size_t>(options.max_conversion_candidates_size, 1, 512);
  const size_t n_best = expand_size;

  const std::string left_context = BuildJasmineLeftContext(*segments);
  std::optional<CachingConnector<true>> bonus_conn;
  if (options.particle_omission_transition_cost_bonus != 0) {
    bonus_conn.emplace(connector_,
                       options.particle_omission_transition_cost_bonus,
                       pos_matcher_);
  }
  auto conn_fn = [this, &bonus_conn](int32_t r, int32_t l) -> int32_t {
    const uint16_t ur = static_cast<uint16_t>(r);
    const uint16_t ul = static_cast<uint16_t>(l);
    if (bonus_conn.has_value()) {
      bonus_conn->ResetCacheIfNecessary(ul);
      return bonus_conn->GetTransitionCost(ur, ul);
    }
    return connector_.GetTransitionCost(ur, ul);
  };

  auto nbest_paths =
      engine->ConvertNBest(left_context, utf16_pos, words, conn_fn, n_best);
  if (nbest_paths.empty()) {
    return false;
  }

  // Convert valid paths into Candidates (preserving Jasmine N-best order).
  // Store accepted candidates in a deque so the top-candidate pointer saved by
  // CandidateFilter stays valid throughout enumeration.
  std::deque<Candidate> built_cands;
  std::vector<double> built_margins;
  built_margins.reserve(nbest_paths.size());

  converter::CandidateFilter filter(user_dictionary_, pos_matcher_,
                                    suggestion_filter_);
  std::vector<const Node* absl_nonnull> top_nodes_ref;

  int prev_cost = std::numeric_limits<int>::min();
  for (size_t pi = 0; pi < nbest_paths.size(); ++pi) {
    const auto& idx_path = nbest_paths[pi].word_indices;
    if (!ValidateJasminePathCoverage(idx_path, node_ptrs, conv_begin,
                                     conv_end)) {
      if (pi == 0) return false;
      continue;
    }
    std::vector<const Node*> path_nodes;
    path_nodes.reserve(idx_path.size());
    bool alpha_invalid = false;
    for (size_t k = 0; k < idx_path.size(); ++k) {
      const Node* n = node_ptrs[static_cast<size_t>(idx_path[k])];
      if (k > 0 && IsBetweenAlphabetKeys(*path_nodes.back(), *n)) {
        alpha_invalid = true;
        break;
      }
      path_nodes.push_back(n);
    }
    if (alpha_invalid) {
      if (pi == 0) return false;
      continue;
    }

    Candidate& cand = built_cands.emplace_back();
    BuildJasmineCandidateFromNodes(path_nodes, prev_his, lattice->eos_node(),
                                   /*fill_inner_segment=*/true, options, &cand);
    if (options.request_type == RequestType::SUGGESTION && pi == 0) {
      cand.attributes |= Attribute::REALTIME_CONVERSION;
    }
    if (built_cands.size() > 1 && cand.cost <= prev_cost) {
      cand.cost = prev_cost + 1;
    }

    std::vector<const Node* absl_nonnull> nonnull_nodes;
    nonnull_nodes.reserve(path_nodes.size());
    for (const Node* n : path_nodes) nonnull_nodes.push_back(n);
    const absl::Span<const Node* absl_nonnull const> current_top_nodes =
        top_nodes_ref.empty() ? absl::MakeConstSpan(nonnull_nodes)
                              : absl::MakeConstSpan(top_nodes_ref);

    const auto filter_res = filter.FilterCandidate(
        options, conv_key, &cand, current_top_nodes, nonnull_nodes);
    if (filter_res == converter::CandidateFilter::STOP_ENUMERATION) {
      built_cands.pop_back();
      break;
    }
    if (filter_res != converter::CandidateFilter::GOOD_CANDIDATE) {
      built_cands.pop_back();
      continue;
    }
    if (top_nodes_ref.empty()) {
      top_nodes_ref = std::move(nonnull_nodes);
    }
    prev_cost = cand.cost;
    built_margins.push_back(nbest_paths[pi].margin);
  }

  if (built_cands.empty()) {
    return false;
  }

  // Normalize both `wcost` and `cost` to preserve Jasmine's N-best ranking
  // across downstream DictionaryPredictor::GetLMCost() rescoring/sorting.
  // Anchoring rank 0 at the minimum LM cost among N-best candidates keeps the
  // natural Mozc LM scale relative to unigram/bigram/user-dictionary results.
  auto pred_base_trans = [&](const Candidate& c) -> int {
    const int t0 = connector_.GetTransitionCost(0, c.lid);
    if (prev_his == nullptr || prev_his->rid == 0) {
      return t0;
    }
    return std::min(connector_.GetTransitionCost(prev_his->rid, c.lid), t0);
  };
  int min_lm = std::numeric_limits<int>::max();
  int min_cost = std::numeric_limits<int>::max();
  for (const Candidate& c : built_cands) {
    min_lm = std::min(min_lm, pred_base_trans(c) + c.wcost);
    min_cost = std::min(min_cost, c.cost);
  }
  int prev_lm = min_lm;
  int prev_norm_cost = min_cost;
  for (size_t i = 0; i < built_cands.size(); ++i) {
    Candidate& c = built_cands[i];
    const int base_t = pred_base_trans(c);
    if (i == 0) {
      c.wcost = min_lm - base_t;
      c.cost = min_cost;
      prev_lm = min_lm;
      prev_norm_cost = min_cost;
    } else {
      const double m = std::max(0.0, built_margins[i]);
      const int margin_step =
          std::clamp<int>(static_cast<int>(m * 200.0), 1, 2000);
      const int cur_lm = base_t + c.wcost;
      const int target_lm =
          std::max(prev_lm + 1, std::max(cur_lm, min_lm + margin_step));
      c.wcost = target_lm - base_t;
      c.cost =
          std::max(prev_norm_cost + 1, std::max(c.cost, min_cost + margin_step));
      prev_lm = target_lm;
      prev_norm_cost = c.cost;
    }
  }

  Segment* target_segment = segments->mutable_conversion_segment(0);
  target_segment->clear_candidates();
  const size_t limit = std::min(built_cands.size(), expand_size);
  for (size_t i = 0; i < limit; ++i) {
    *target_segment->add_candidate() = std::move(built_cands[i]);
  }
  InsertDummyCandidates(target_segment, expand_size);
  segments->set_jasmine_applied(true);
  return true;
}

bool ImmutableConverter::MaybeApplyJasmineConversion(
    const ConversionOptions& options, const Segments& segments,
    Lattice* lattice, JasmineConversionHints* hints) const {
  if (options.request_type != RequestType::CONVERSION || lattice == nullptr) {
    return false;
  }

  jasmine::JasmineEngine* engine = jasmine::JasmineEngine::Default();
  if (!engine->IsAvailable()) {
    return false;
  }

  size_t conv_begin = 0;
  for (const Segment& seg : segments.history_segments()) {
    conv_begin += seg.key().size();
  }
  const absl::string_view full_key = lattice->key();
  const size_t conv_end = full_key.size();
  if (conv_begin >= conv_end) {
    return false;
  }

  // Locate the last history node (or BOS) along the forward-Viterbi next chain.
  Node* prev_his = lattice->bos_node();
  for (Node* n = prev_his->next;
       n != nullptr && n->next != nullptr && n->node_type == Node::HIS_NODE;
       n = n->next) {
    prev_his = n;
  }
  if (prev_his == nullptr || prev_his->end_pos != conv_begin) {
    return false;
  }

  // Snapshot original forward-Viterbi node chain and preserve user-dictionary
  // entries when forward Viterbi selected any.
  std::vector<Node*> viterbi_nodes;
  for (Node* n = prev_his->next; n != nullptr && n != lattice->eos_node();
       n = n->next) {
    if ((n->attributes & Node::USER_DICTIONARY) != 0) {
      return false;
    }
    viterbi_nodes.push_back(n);
  }
  if (viterbi_nodes.empty()) {
    return false;
  }

  // Decompose conversion segments into per-segment slices matching Viterbi's
  // hard segment boundaries:
  // - FIXED_VALUE: keep original CON_NODE chain and append fixed value to left
  //   context.
  // - FIXED_BOUNDARY / FREE: apply Jasmine strictly within each segment's
  //   bounds (never merging adjacent FREE slices so nodes spanning an existing
  //   segment boundary with stale/uninitialized Viterbi costs are never picked).
  struct ConversionSlice {
    size_t begin_pos = 0;
    size_t end_pos = 0;
    bool is_fixed_value = false;
    std::string fixed_value;
  };
  std::vector<ConversionSlice> slices;
  size_t seg_offset = conv_begin;
  for (const Segment& seg : segments.conversion_segments()) {
    const size_t seg_end = seg_offset + seg.key().size();
    if (seg.segment_type() == Segment::FIXED_VALUE) {
      ConversionSlice s;
      s.begin_pos = seg_offset;
      s.end_pos = seg_end;
      s.is_fixed_value = true;
      if (seg.candidates_size() > 0) {
        s.fixed_value = seg.candidate(0).value;
      }
      slices.push_back(std::move(s));
    } else {
      slices.push_back(ConversionSlice{seg_offset, seg_end, false, ""});
    }
    seg_offset = seg_end;
  }
  if (seg_offset != conv_end || slices.empty()) {
    return false;
  }

  auto extract_viterbi_slice = [&](size_t s_begin,
                                   size_t s_end) -> std::vector<Node*> {
    std::vector<Node*> out;
    size_t expect = s_begin;
    for (Node* n : viterbi_nodes) {
      if (n->end_pos <= s_begin) continue;
      if (n->begin_pos >= s_end) break;
      if (n->begin_pos != expect || n->end_pos > s_end) return {};
      out.push_back(n);
      expect = n->end_pos;
    }
    return (expect == s_end) ? out : std::vector<Node*>{};
  };

  const bool strip_penalty = ShouldStripJasminePenalty();
  auto conn_fn = [this](int32_t r, int32_t l) -> int32_t {
    return connector_.GetTransitionCost(static_cast<uint16_t>(r),
                                        static_cast<uint16_t>(l));
  };

  std::string running_left_context = BuildJasmineLeftContext(segments);
  std::vector<Node*> final_chain;
  final_chain.reserve(viterbi_nodes.size() + 8);
  bool any_applied = false;
  Node* cur_prev_node = prev_his;

  for (const ConversionSlice& slice : slices) {
    std::vector<Node*> fallback_nodes =
        extract_viterbi_slice(slice.begin_pos, slice.end_pos);
    if (fallback_nodes.empty()) {
      return false;
    }

    if (slice.is_fixed_value) {
      for (Node* n : fallback_nodes) final_chain.push_back(n);
      if (!slice.fixed_value.empty()) {
        running_left_context.append(slice.fixed_value);
      } else {
        for (const Node* n : fallback_nodes) {
          running_left_context.append(n->value);
        }
      }
      cur_prev_node = final_chain.back();
      continue;
    }

    const absl::string_view slice_key =
        full_key.substr(slice.begin_pos, slice.end_pos - slice.begin_pos);
    std::vector<int32_t> byte_to_utf16;
    int32_t utf16_pos = 0;
    bool slice_applied = false;

    if (BuildByteToUtf16Map(slice_key, &byte_to_utf16, &utf16_pos)) {
      std::vector<jasmine::JasmineReranker::Word> words;
      std::vector<Node*> node_ptrs;
      words.reserve(slice_key.size() * 8);
      node_ptrs.reserve(slice_key.size() * 8);

      for (size_t pos = slice.begin_pos; pos < slice.end_pos; ++pos) {
        for (Node* node : lattice->begin_nodes(pos)) {
          if (node->node_type != Node::NOR_NODE) continue;
          if (node->prev == nullptr) continue;
          if (node->begin_pos < slice.begin_pos ||
              node->end_pos > slice.end_pos ||
              node->begin_pos >= node->end_pos) {
            continue;
          }
          if (node->constrained_prev != nullptr &&
              node->constrained_prev != cur_prev_node) {
            continue;
          }
          if (node->value.empty()) continue;

          const int32_t u_begin = byte_to_utf16[node->begin_pos - slice.begin_pos];
          const int32_t u_end = byte_to_utf16[node->end_pos - slice.begin_pos];
          if (u_begin < 0 || u_end <= u_begin) continue;

          int32_t wcost = node->wcost;
          if (strip_penalty) {
            if (!options.disable_prefix_penalty &&
                node->begin_pos == conv_begin) {
              wcost -= segmenter_.GetPrefixPenalty(node->lid);
            }
            if (node->end_pos == conv_end) {
              wcost -= segmenter_.GetSuffixPenalty(node->rid);
            }
          }

          jasmine::JasmineReranker::Word w;
          w.start = u_begin;
          w.len = u_end - u_begin;
          w.surface = node->value;
          w.lid = node->lid;
          w.rid = node->rid;
          w.cost = wcost;
          words.push_back(std::move(w));
          node_ptrs.push_back(node);
        }
      }

      if (!words.empty()) {
        const size_t n_best = (hints != nullptr) ? 8 : 1;
        auto res = engine->ConvertDetailed(running_left_context, utf16_pos,
                                           words, conn_fn, n_best,
                                           /*collect_decisions=*/hints != nullptr);
        if (!res.paths.empty() &&
            ValidateJasminePathCoverage(res.paths[0].word_indices, node_ptrs,
                                        slice.begin_pos, slice.end_pos)) {
          for (int32_t idx : res.paths[0].word_indices) {
            Node* n = node_ptrs[static_cast<size_t>(idx)];
            final_chain.push_back(n);
            running_left_context.append(n->value);
          }
          if (hints != nullptr) {
            for (const auto& dp : res.decisions) {
              if (dp.candidates.empty()) continue;
              const int32_t first_idx = dp.candidates[0].word_index;
              if (first_idx < 0 ||
                  static_cast<size_t>(first_idx) >= node_ptrs.size()) {
                continue;
              }
              JasmineConversionHints::DecisionNodes dn;
              dn.begin_pos = node_ptrs[static_cast<size_t>(first_idx)]->begin_pos;
              dn.ranked_nodes.reserve(dp.candidates.size());
              for (const auto& sc : dp.candidates) {
                if (sc.word_index >= 0 &&
                    static_cast<size_t>(sc.word_index) < node_ptrs.size()) {
                  dn.ranked_nodes.push_back(
                      node_ptrs[static_cast<size_t>(sc.word_index)]);
                }
              }
              hints->decisions.push_back(std::move(dn));
            }
            for (size_t pi = 1; pi < res.paths.size(); ++pi) {
              if (!ValidateJasminePathCoverage(res.paths[pi].word_indices,
                                               node_ptrs, slice.begin_pos,
                                               slice.end_pos)) {
                continue;
              }
              std::vector<const Node*> alt;
              alt.reserve(res.paths[pi].word_indices.size());
              for (int32_t idx : res.paths[pi].word_indices) {
                alt.push_back(node_ptrs[static_cast<size_t>(idx)]);
              }
              hints->alt_paths.push_back(std::move(alt));
            }
          }
          slice_applied = true;
          any_applied = true;
        }
      }
    }

    if (!slice_applied) {
      for (Node* n : fallback_nodes) {
        final_chain.push_back(n);
        running_left_context.append(n->value);
      }
    }
    cur_prev_node = final_chain.back();
  }

  if (!any_applied) {
    return false;
  }

  // Validate contiguous coverage over [conv_begin, conv_end] before relinking.
  size_t expected_pos = conv_begin;
  for (const Node* n : final_chain) {
    if (n->begin_pos != expected_pos) return false;
    expected_pos = n->end_pos;
  }
  if (expected_pos != conv_end) {
    return false;
  }

  // Non-destructively relink only node->next; leave node->cost and node->prev
  // intact so NBestGenerator's A* search remains admissible.
  Node* cur = prev_his;
  for (Node* next_node : final_chain) {
    cur->next = next_node;
    cur = next_node;
  }
  cur->next = lattice->eos_node();
  return true;
}

// faster Viterbi algorithm for prediction
//
// Run simple Viterbi algorithm with contracting the same lid and rid.
// Because the original Viterbi has speciall nodes, we should take it
// consideration.
// 1. CONNECTED nodes: are normal nodes.
// 2. WEAK_CONNECTED nodes: don't occur in prediction, so we do not have to
//    consider about them.
// 3. NOT_CONNECTED nodes: occur when they are between history nodes and
//    normal nodes.
// For NOT_CONNECTED nodes, we should run Viterbi for history nodes first,
// and do it for normal nodes second. The function "PredictionViterbiSub"
// runs Viterbi for positions between calc_begin_pos and calc_end_pos,
// inclusive.
//
// We cannot apply this function in suggestion because in suggestion there are
// WEAK_CONNECTED nodes and this function is not designed for them.
//
// TODO(toshiyuki): We may be able to use faster viterbi for
// conversion/suggestion if we use richer info as contraction group.

bool ImmutableConverter::PredictionViterbi(const ConversionOptions& options,
                                           const Segments& segments,
                                           Lattice* lattice) const {
  const size_t key_length = lattice->key().size();
  size_t history_length = 0;
  for (const Segment& segment : segments.history_segments()) {
    history_length += segment.key().size();
  }
  PredictionViterbiInternal(options, 0, history_length, lattice);
  PredictionViterbiInternal(options, history_length, key_length, lattice);

  Node* absl_nonnull node = lattice->eos_node();
  Node* prev = nullptr;
  while (node->prev != nullptr) {
    prev = node->prev;
    prev->next = node;
    node = prev;
  }

  if (lattice->bos_node() != prev) {
    LOG(WARNING) << "cannot make lattice";
    return false;
  }

  return true;
}

namespace {

// Mapping from lnode's rid to (cost, Node) of best way/cost, and vice versa.
// Note that, the average number of lid/rid variation is less than 30 in
// most cases. So, in order to avoid too many allocations for internal
// nodes of std::map, we use vector of key-value pairs.
using CostAndNode = std::pair<int, Node*>;
using BestMap = std::vector<std::pair<int, CostAndNode>>;

BestMap::iterator LowerBound(BestMap& best_map,
                             const std::pair<int, CostAndNode>& key) {
  return std::lower_bound(
      best_map.begin(), best_map.end(), key,
      [](const std::pair<int, CostAndNode>& l,
         const std::pair<int, CostAndNode>& r) { return l.first < r.first; });
}

template <typename TConnector>
void PredictionViterbiInternalImpl(TConnector& connector, size_t pos,
                                   int calc_end_pos, Lattice* lattice,
                                   BestMap* lbest, BestMap* rbest) {
  lbest->clear();
  const CostAndNode kInvalidValue(INT_MAX, nullptr);

  for (Node* lnode : lattice->end_nodes(pos)) {
    const int rid = lnode->rid;
    const BestMap::value_type key(rid, kInvalidValue);
    const BestMap::iterator iter = LowerBound(*lbest, key);
    if (iter == lbest->end() || iter->first != rid) {
      lbest->insert(
          iter, BestMap::value_type(rid, std::make_pair(lnode->cost, lnode)));
    } else if (lnode->cost < iter->second.first) {
      iter->second.first = lnode->cost;
      iter->second.second = lnode;
    }
  }

  if (lbest->empty()) {
    return;
  }

  rbest->clear();
  for (Node* rnode : lattice->begin_nodes(pos)) {
    if (rnode->end_pos > calc_end_pos) {
      continue;
    }
    const BestMap::value_type key(rnode->lid, kInvalidValue);
    const BestMap::const_iterator iter = LowerBound(*rbest, key);
    if (iter == rbest->end() || iter->first != rnode->lid) {
      rbest->insert(iter, key);
    }
  }

  if (rbest->empty()) {
    return;
  }

  for (BestMap::value_type& riter : *rbest) {
    connector.ResetCacheIfNecessary(riter.first);
    for (BestMap::value_type& liter : *lbest) {
      const int cost = liter.second.first +
                       connector.GetTransitionCost(liter.first, riter.first);
      if (cost < riter.second.first) {
        riter.second.first = cost;
        riter.second.second = liter.second.second;
      }
    }
  }

  for (Node* rnode : lattice->begin_nodes(pos)) {
    if (rnode->end_pos > calc_end_pos) {
      continue;
    }
    const BestMap::value_type key(rnode->lid, kInvalidValue);
    const BestMap::const_iterator iter = LowerBound(*rbest, key);
    if (iter == rbest->end() || iter->first != rnode->lid ||
        iter->second.second == nullptr) {
      continue;
    }

    rnode->cost = iter->second.first + rnode->wcost;
    rnode->prev = iter->second.second;
  }
}

}  // namespace

void ImmutableConverter::PredictionViterbiInternal(
    const ConversionOptions& options, int calc_begin_pos, int calc_end_pos,
    Lattice* lattice) const {
  DCHECK_LE(calc_begin_pos, calc_end_pos);
  BestMap lbest, rbest;
  lbest.reserve(128);
  rbest.reserve(128);

  auto run_viterbi_loop = [&](auto& conn) {
    for (size_t pos = calc_begin_pos; pos <= calc_end_pos; ++pos) {
      PredictionViterbiInternalImpl(conn, pos, calc_end_pos, lattice, &lbest,
                                    &rbest);
    }
  };

  if (options.particle_omission_transition_cost_bonus == 0) {
    CachingConnector<false> conn(connector_, 0, pos_matcher_);
    run_viterbi_loop(conn);
  } else {
    CachingConnector<true> conn(connector_,
                                options.particle_omission_transition_cost_bonus,
                                pos_matcher_);
    run_viterbi_loop(conn);
  }
}

bool ImmutableConverter::MakeLattice(const ConversionOptions& options,
                                     Segments* segments,
                                     Lattice* lattice) const {
  if (segments == nullptr) {
    LOG(ERROR) << "Segments is nullptr";
    return false;
  }

  if (lattice == nullptr) {
    LOG(ERROR) << "Lattice is nullptr";
    return false;
  }

  if (segments->segments_size() >= kMaxSegmentsSize) {
    LOG(WARNING) << "too many segments";
    return false;
  }

  NormalizeHistorySegments(segments);

  const bool is_reverse =
      (options.request_type == RequestType::REVERSE_CONVERSION);

  const bool is_prediction = (options.request_type == RequestType::SUGGESTION ||
                              options.request_type == RequestType::PREDICTION);

  // In suggestion mode, ImmutableConverter will not accept multiple-segments.
  // The result always consists of one segment.
  if (is_reverse || is_prediction) {
    const Segments::range conversion_segments = segments->conversion_segments();
    if (conversion_segments.size() != 1 ||
        conversion_segments.front().segment_type() != Segment::FREE) {
      LOG(WARNING) << "ImmutableConverter doesn't support constrained requests";
      return false;
    }
  }

  // Make the conversion key.
  std::string conversion_key;
  for (const Segment& segment : segments->conversion_segments()) {
    DCHECK(!segment.key().empty());
    conversion_key.append(segment.key());
  }
  const size_t max_char_len =
      is_reverse ? kMaxCharLengthForReverseConversion : kMaxCharLength;
  if (conversion_key.empty() || conversion_key.size() >= max_char_len) {
    LOG(WARNING) << "Conversion key is empty or too long: " << conversion_key;
    return false;
  }

  // Make the history key.
  std::string history_key;
  for (const Segment& segment : segments->history_segments()) {
    DCHECK(!segment.key().empty());
    history_key.append(segment.key());
  }
  // Check if the total length (length of history_key + conversion_key) doesn't
  // exceed the maximum key length. If it exceeds the limit, we simply clears
  // such useless history segments, which is acceptable because such cases
  // rarely happen in normal use cases.
  if (history_key.size() + conversion_key.size() >= max_char_len) {
    LOG(WARNING) << "Clear history segments due to the limit of key length.";
    segments->clear_history_segments();
    history_key.clear();
  }

  {
    std::string key = absl::StrCat(history_key, conversion_key);
    lattice->SetKey(std::move(key), options.bos_id);
  }

  if (is_reverse) {
    // Reverse lookup for each prefix string in key is slow with current
    // implementation, so run it for them at once and cache the result.
    dictionary_.PopulateReverseLookupCache(lattice->key());
  }

  bool is_valid_lattice = true;
  // Perform the main part of lattice construction.
  if (!MakeLatticeNodesForHistorySegments(*segments, options, lattice) ||
      lattice->end_nodes(history_key.size()).empty()) {
    is_valid_lattice = false;
  }

  // Can not apply key corrector to invalid lattice.
  if (is_valid_lattice) {
    MakeLatticeNodesForConversionSegments(*segments, options, history_key,
                                          lattice);
  }

  if (is_reverse) {
    // No reverse look up will happen afterwards.
    dictionary_.ClearReverseLookupCache();
  }

  if (!is_valid_lattice) {
    // Safely bail out, since reverse look up cache was released already.
    return false;
  }

  if (lattice->end_nodes(lattice->key().size()).empty()) {
    LOG(WARNING) << "cannot build lattice from input";
    return false;
  }

  ApplyPrefixSuffixPenalty(options, conversion_key, lattice);

  // Re-segment personal-names, numbers ...etc
  if (options.request_type == RequestType::CONVERSION) {
    Resegment(*segments, history_key, conversion_key, lattice);
  }

  return true;
}

bool ImmutableConverter::MakeLatticeNodesForHistorySegments(
    const Segments& segments, const ConversionOptions& options,
    Lattice* lattice) const {
  const bool is_reverse =
      (options.request_type == RequestType::REVERSE_CONVERSION);
  const size_t history_segments_size = segments.history_segments_size();

  size_t segments_pos = 0;
  uint16_t last_rid = 0;

  for (size_t s = 0; s < history_segments_size; ++s) {
    const Segment& segment = segments.segment(s);
    if (segment.segment_type() != Segment::HISTORY &&
        segment.segment_type() != Segment::SUBMITTED) {
      LOG(WARNING) << "inconsistent history";
      return false;
    }
    if (segment.key().empty()) {
      LOG(WARNING) << "invalid history: key is empty";
      return false;
    }
    const Candidate& candidate = segment.candidate(0);

    // Add a virtual nodes corresponding to HISTORY segments.
    Node* absl_nonnull rnode = lattice->NewNode();
    rnode->lid = candidate.lid;
    rnode->rid = candidate.rid;
    rnode->wcost = 0;
    rnode->value = candidate.value;
    rnode->key = segment.key();
    rnode->node_type = Node::HIS_NODE;
    lattice->Insert(segments_pos, rnode);

    // For the last history segment,  we also insert a new node having
    // EOS part-of-speech. Viterbi algorithm will find the
    // best path from rnode(context) and rnode2(EOS).
    if (s + 1 == history_segments_size && candidate.rid != 0) {
      Node* absl_nonnull rnode2 = lattice->NewNode();
      rnode2->lid = candidate.lid;
      rnode2->rid = 0;  // 0 is BOS/EOS

      // This cost was originally set to 1500.
      // It turned out this penalty was so strong that it caused some
      // undesirable conversions like "の-なまえ" -> "の-な前" etc., so we
      // changed this to 0.
      // Reducing the cost promotes context-unaware conversions, and this may
      // have some unexpected side effects.
      // TODO(team): Figure out a better way to set the cost using
      // boundary.def-like approach.
      rnode2->wcost = 0;
      rnode2->value = candidate.value;
      rnode2->key = segment.key();
      rnode2->node_type = Node::HIS_NODE;
      lattice->Insert(segments_pos, rnode2);
    }

    // Dictionary lookup for the candidates which are
    // overlapping between history and conversion.
    // Check only the last history segment at this moment.
    //
    // Example: history "おいかわ(及川)", conversion: "たくや"
    // Here, try to find "おいかわたくや(及川卓也)" from dictionary
    // and insert "卓也" as a new word node with a modified cost
    //
    // Note: The overlapping lookup is disabled for prediction, because it can
    // produce noisy realtime candidates such as "て配" for the history "に",
    // which comes from "にて" + "配".
    // The bigram-like lookup ("卓也" from "及川") is covered in
    // dictionary_predictor.
    const bool is_prediction =
        (options.request_type == RequestType::SUGGESTION ||
         options.request_type == RequestType::PREDICTION);
    if (!is_prediction && s + 1 == history_segments_size) {
      for (const Node* compound_node :
           Lookup(segments_pos, options, is_reverse, lattice)) {
        // No overlaps
        if (compound_node->key.size() <= rnode->key.size() ||
            compound_node->value.size() <= rnode->value.size() ||
            !compound_node->key.starts_with(rnode->key) ||
            !compound_node->value.starts_with(rnode->value)) {
          // not a prefix
          continue;
        }

        // Must be in the same POS group.
        // http://b/issue?id=2977618
        if (pos_group_.GetPosGroup(candidate.lid) !=
            pos_group_.GetPosGroup(compound_node->lid)) {
          continue;
        }

        // make new virtual node
        Node* absl_nonnull new_node = lattice->NewNode();

        // get the suffix part ("たくや/卓也")
        new_node->key.assign(compound_node->key, rnode->key.size(),
                             compound_node->key.size() - rnode->key.size());
        new_node->value.assign(
            compound_node->value, rnode->value.size(),
            compound_node->value.size() - rnode->value.size());

        // rid/lid are derived from the compound.
        // lid is just an approximation
        new_node->rid = compound_node->rid;
        new_node->lid = compound_node->lid;
        new_node->node_type = Node::NOR_NODE;
        new_node->attributes |= Attribute::CONTEXT_SENSITIVE;

        // New cost recalcuration:
        //
        // compound_node->wcost * (candidate len / compound_node len)
        // - trans(candidate.rid, new_node.lid)
        new_node->wcost =
            compound_node->wcost * candidate.value.size() /
                compound_node->value.size() -
            connector_.GetTransitionCost(candidate.rid, new_node->lid);

        MOZC_VLOG(2) << " compound_node->lid=" << compound_node->lid
                     << " compound_node->rid=" << compound_node->rid
                     << " compound_node->wcost=" << compound_node->wcost;
        MOZC_VLOG(2) << " last_rid=" << last_rid
                     << " candidate.lid=" << candidate.lid
                     << " candidate.rid=" << candidate.rid
                     << " candidate.cost=" << candidate.cost
                     << " candidate.wcost=" << candidate.wcost;
        MOZC_VLOG(2) << " new_node->wcost=" << new_node->wcost;

        new_node->constrained_prev = rnode;

        // Added as new node
        lattice->Insert(segments_pos + rnode->key.size(), new_node);

        MOZC_VLOG(2) << "Added: " << new_node->key << " " << new_node->value;
      }
    }

    // update segment pos
    segments_pos += rnode->key.size();
    last_rid = rnode->rid;
  }
  return true;
}

void ImmutableConverter::MakeLatticeNodesForConversionSegments(
    const Segments& segments, const ConversionOptions& options,
    absl::string_view history_key, Lattice* lattice) const {
  absl::string_view key = lattice->key();
  const bool is_conversion = (options.request_type == RequestType::CONVERSION);
  // Do not use KeyCorrector if user changes the boundary.
  // http://b/issue?id=2804996
  std::unique_ptr<KeyCorrector> key_corrector;
  if (is_conversion && !segments.resized()) {
    KeyCorrector::InputMode mode = KeyCorrector::ROMAN;
    if (options.input_mode == ConversionOptions::InputMode::KANA) {
      mode = KeyCorrector::KANA;
    }
    key_corrector =
        std::make_unique<KeyCorrector>(key, mode, history_key.size());
  }

  const bool is_reverse =
      (options.request_type == RequestType::REVERSE_CONVERSION);
  for (size_t pos = history_key.size(); pos < key.size(); ++pos) {
    if (lattice->end_nodes(pos).empty()) continue;

    std::vector<Node*> rnodes = Lookup(pos, options, is_reverse, lattice);
    if (is_conversion) {
      AddCompoundNumberNodes(key.substr(pos), lattice, &rnodes);
    }
    // If history key is NOT empty and user input seems to starts with
    // a particle ("はにで..."), mark the node as STARTS_WITH_PARTICLE.
    // We change the segment boundary if STARTS_WITH_PARTICLE attribute
    // is assigned.
    if (!history_key.empty() && pos == history_key.size()) {
      for (Node* node : rnodes) {
        if (pos_matcher_.IsAcceptableParticleAtBeginOfSegment(node->lid) &&
            node->lid == node->rid) {  // not a compound.
          node->attributes |= Node::STARTS_WITH_PARTICLE;
        }
      }
    }
    lattice->Insert(pos, rnodes);
    InsertCorrectedNodes(pos, key, options, key_corrector.get(), dictionary_,
                         lattice);
  }
}

void ImmutableConverter::ApplyPrefixSuffixPenalty(
    const ConversionOptions& options, absl::string_view conversion_key,
    Lattice* lattice) const {
  absl::string_view key = lattice->key();
  DCHECK_LE(conversion_key.size(), key.size());

  if (!options.disable_prefix_penalty) {
    for (Node* node :
         lattice->begin_nodes(key.size() - conversion_key.size())) {
      // TODO(taku):
      // We might be able to tweak the penalty according to
      // the size of history segments.
      // If history-segments is non-empty, we can make the
      // penalty smaller so that history context is more likely
      // selected.
      node->wcost += segmenter_.GetPrefixPenalty(node->lid);
    }
  }

  for (Node* node : lattice->end_nodes(key.size())) {
    node->wcost += segmenter_.GetSuffixPenalty(node->rid);
  }
}

void ImmutableConverter::Resegment(const Segments& segments,
                                   absl::string_view history_key,
                                   absl::string_view conversion_key,
                                   Lattice* lattice) const {
  for (size_t pos = history_key.size();
       pos < history_key.size() + conversion_key.size(); ++pos) {
    ApplyResegmentRules(pos, lattice);
  }

  // Enable constrained node.
  size_t segments_pos = 0;
  for (const Segment& segment : segments) {
    if (segment.segment_type() == Segment::FIXED_VALUE) {
      const Candidate& candidate = segment.candidate(0);
      Node* absl_nonnull rnode = lattice->NewNode();
      rnode->lid = candidate.lid;
      rnode->rid = candidate.rid;
      rnode->wcost = kMinCost;
      rnode->value = candidate.value;
      rnode->key = segment.key();
      rnode->node_type = Node::CON_NODE;
      lattice->Insert(segments_pos, rnode);
    }
    segments_pos += segment.key().size();
  }
}

bool ImmutableConverter::IsSegmentEndNode(const ConversionOptions& options,
                                          const Segments& segments,
                                          const Node* node,
                                          absl::Span<const uint16_t> group,
                                          bool is_single_segment) const {
  DCHECK(node->next);
  if (node->next->node_type == Node::EOS_NODE) {
    return true;
  }

  // In reverse conversion, group consecutive white spaces into one segment.
  // For example, "ほん むりょう" -> "ほん", " ", "むりょう".
  if (options.request_type == RequestType::REVERSE_CONVERSION) {
    const bool this_node_is_ws = ContainsWhiteSpacesOnly(node->key);
    const bool next_node_is_ws = ContainsWhiteSpacesOnly(node->next->key);
    if (this_node_is_ws) {
      return !next_node_is_ws;
    }
    if (next_node_is_ws) {
      return true;
    }
    // If this and next nodes are both non-white spaces, fall back to the
    // subsequent logic.
  }

  const Segment& old_segment = segments.segment(group[node->begin_pos]);
  // |node| and |node->next| should be in same segment due to FIXED_BOUNDAY
  // |node->next| is NOT a boundary. Very strong constraint.
  if (group[node->begin_pos] == group[node->next->begin_pos] &&
      old_segment.segment_type() == Segment::FIXED_BOUNDARY) {
    return false;
  }

  // |node->next| is a boundary. Very strong constraint.
  if (group[node->begin_pos] != group[node->next->begin_pos]) {
    return true;
  }

  // CON_NODE is generated for FIXED_VALUE candidate.
  if (node->node_type == Node::CON_NODE) {
    return true;
  }

  // Grammatically segmented.
  if (segmenter_.IsBoundary(*node, *node->next, is_single_segment)) {
    return true;
  }

  return false;
}

Segment* ImmutableConverter::GetInsertTargetSegment(
    const Lattice& lattice, absl::Span<const uint16_t> group,
    InsertCandidatesType type, size_t begin_pos, const Node* node,
    Segments* segments) const {
  if (type != MULTI_SEGMENTS) {
    // Realtime conversion that produces only one segment.
    return segments->mutable_segment(segments->segments_size() - 1);
  }

  // 'Normal' conversion. Add new segment and initialize it.
  Segment* segment = segments->add_segment();
  DCHECK(segment);
  segment->clear_candidates();
  segment->set_key(lattice.key().substr(begin_pos, node->end_pos - begin_pos));
  const Segment& old_segment = segments->segment(group[node->begin_pos]);
  segment->set_segment_type(old_segment.segment_type());
  return segment;
}

void ImmutableConverter::InsertCandidates(
    const ConversionOptions& options, Segments* segments,
    const Lattice& lattice, absl::Span<const uint16_t> group,
    size_t max_candidates_size, InsertCandidatesType type,
    const JasmineConversionHints* jasmine_hints) const {
  if (options.particle_omission_transition_cost_bonus == 0) {
    CachingConnector<false> conn(connector_, 0, pos_matcher_);
    InsertCandidatesImpl(conn, options, segments, lattice, group,
                         max_candidates_size, type, jasmine_hints);
  } else {
    CachingConnector<true> conn(connector_,
                                options.particle_omission_transition_cost_bonus,
                                pos_matcher_);
    InsertCandidatesImpl(conn, options, segments, lattice, group,
                         max_candidates_size, type, jasmine_hints);
  }
}

template <typename TConnector>
void ImmutableConverter::InsertCandidatesImpl(
    TConnector& conn, const ConversionOptions& options, Segments* segments,
    const Lattice& lattice, absl::Span<const uint16_t> group,
    size_t max_candidates_size, InsertCandidatesType type,
    const JasmineConversionHints* jasmine_hints) const {
  // skip HIS_NODE(s)
  const Node* absl_nonnull prev = lattice.bos_node();
  for (Node* node = lattice.bos_node()->next;
       node->next != nullptr && node->node_type == Node::HIS_NODE;
       node = node->next) {
    prev = node;
  }

  const size_t expand_size = std::clamp<size_t>(max_candidates_size, 1, 512);

  const bool is_single_segment =
      (type == SINGLE_SEGMENT || type == FIRST_INNER_SEGMENT);

  NBestGenerator<TConnector> nbest_generator(user_dictionary_, segmenter_, conn,
                                             pos_matcher_, lattice,
                                             suggestion_filter_);

  std::string original_key;
  for (const Segment& segment : segments->conversion_segments()) {
    original_key.append(segment.key());
  }

  size_t begin_pos = std::string::npos;
  for (Node* node = prev->next; node->next != nullptr; node = node->next) {
    if (begin_pos == std::string::npos) {
      begin_pos = node->begin_pos;
    }

    if (!IsSegmentEndNode(options, *segments, node, group, is_single_segment)) {
      continue;
    }

    Segment* segment =
        GetInsertTargetSegment(lattice, group, type, begin_pos, node, segments);
    DCHECK(segment);

    typename NBestGenerator<TConnector>::Options nbest_options;
    if (type == SINGLE_SEGMENT || type == FIRST_INNER_SEGMENT) {
      // For real time conversion.
      nbest_options.boundary_mode = NBestGenerator<TConnector>::ONLY_EDGE;
      nbest_options.candidate_mode |=
          NBestGenerator<TConnector>::FILL_INNER_SEGMENT_INFO;
    } else if (segment->segment_type() == Segment::FIXED_BOUNDARY) {
      // Boundary is specified. Skip boundary check in n-best generator.
      nbest_options.boundary_mode = NBestGenerator<TConnector>::ONLY_MID;
    }
    if (type == FIRST_INNER_SEGMENT) {
      // Inserts only first segment from realtime conversion path.
      nbest_options.candidate_mode |=
          NBestGenerator<TConnector>::BUILD_FROM_ONLY_FIRST_INNER_SEGMENT;
      nbest_options.candidate_mode |=
          NBestGenerator<TConnector>::FILL_INNER_SEGMENT_INFO;
    }
    nbest_generator.Reset(*prev, *(node->next), nbest_options);
    nbest_generator.SetCandidates(options, original_key, expand_size, *segment);

    if (type == MULTI_SEGMENTS && jasmine_hints != nullptr &&
        node->node_type != Node::CON_NODE) {
      PromoteJasmineSegmentCandidates(begin_pos, node->end_pos, *jasmine_hints,
                                      segment);
    }

    if (type == MULTI_SEGMENTS || type == SINGLE_SEGMENT) {
      InsertDummyCandidates(segment, expand_size);
    }

    if (node->node_type == Node::CON_NODE) {
      segment->set_segment_type(Segment::FIXED_VALUE);
    }

    begin_pos = std::string::npos;
    prev = node;
  }
}

bool ImmutableConverter::MakeSegments(
    const ConversionOptions& options, const Lattice& lattice,
    Segments* segments, const JasmineConversionHints* jasmine_hints) const {
  if (segments == nullptr) {
    LOG(WARNING) << "Segments is nullptr";
    return false;
  }

  const std::vector<uint16_t> group = MakeGroup(*segments);
  const RequestType type = options.request_type;

  if (type == RequestType::CONVERSION ||
      type == RequestType::REVERSE_CONVERSION) {
    InsertCandidatesForConversion(options, lattice, group, segments,
                                  jasmine_hints);
  } else {
    InsertCandidatesForPrediction(options, lattice, group, segments);
  }

  return true;
}

void ImmutableConverter::InsertCandidatesForConversion(
    const ConversionOptions& options, const Lattice& lattice,
    absl::Span<const uint16_t> group, Segments* segments,
    const JasmineConversionHints* jasmine_hints) const {
  DCHECK(!options.create_partial_candidates);
  // Currently, we assume that REVERSE_CONVERSION only
  // requires 1 result.
  // TODO(taku): support to set the size on REVESER_CONVERSION mode.
  const size_t max_candidates_size =
      ((options.request_type == RequestType::REVERSE_CONVERSION)
           ? 1
           : options.max_conversion_candidates_size);

  // InsertCandidates inserts new segments after the existing
  // conversion segments. So we have to erase old conversion segments.
  // We have to keep old segments for calling InsertCandidates because
  // we need segment constraints like FIXED_BOUNDARY.
  // TODO(toshiyuki): We want more beautiful structure.
  const size_t old_conversion_segments_size =
      segments->conversion_segments_size();
  InsertCandidates(options, segments, lattice, group, max_candidates_size,
                   MULTI_SEGMENTS, jasmine_hints);
  if (old_conversion_segments_size > 0) {
    segments->erase_segments(segments->history_segments_size(),
                             old_conversion_segments_size);
  }
}

void ImmutableConverter::InsertCandidatesForRealtimeWithCandidateChecker(
    const ConversionOptions& options, const Lattice& lattice,
    absl::Span<const uint16_t> group, Segments* segments) const {
  constexpr int kSingleSegmentCharCoverage = 12;
  Segment* target_segment = segments->mutable_conversion_segment(0);
  absl::flat_hash_set<std::string> added;
  Segments tmp_segments = *segments;
  {
    // Candidates for the whole path
    constexpr int kMaxSize = 3;
    InsertCandidates(options, &tmp_segments, lattice, group, kMaxSize,
                     SINGLE_SEGMENT);

    // At least one candidate should be added.
    // Skip to add the similar candidates unless the char coverage is still
    // available.
    DCHECK_GT(tmp_segments.conversion_segment(0).candidates_size(), 0);
    const auto& top_cand = tmp_segments.conversion_segment(0).candidate(0);
    const std::vector<absl::string_view> top_boundary =
        GetBoundaryInfo(top_cand);
    int remaining_char_coverage = kSingleSegmentCharCoverage;
    for (int i = 0; i < tmp_segments.conversion_segment(0).candidates_size();
         ++i) {
      const auto& c = tmp_segments.conversion_segment(0).candidate(i);
      constexpr int kCostDiff = 2302;  // 500*log(100)
      if (c.cost - top_cand.cost > kCostDiff) {
        continue;
      }
      if (i != 0 && GetBoundaryInfo(c) == top_boundary &&
          remaining_char_coverage < 0) {
        // Skip to add the similar candidates when there is no remaining
        // coverage.
        continue;
      }
      Candidate* candidate = target_segment->add_candidate();
      *candidate = c;
      added.insert(c.value);
      remaining_char_coverage -= Util::CharsLen(c.value);
    }
  }
  tmp_segments.mutable_conversion_segment(0)->clear_candidates();

  {
    // Candidates for the first segment of each n-best path.
    InsertCandidates(options, &tmp_segments, lattice, group,
                     options.max_conversion_candidates_size -
                         target_segment->candidates_size(),
                     FIRST_INNER_SEGMENT);
    constexpr int kMaxCostDiffForFirstInnerSegment = 3107;  // 500*log(500)
    FirstInnerSegmentCandidateChecker checker(*target_segment,
                                              kMaxCostDiffForFirstInnerSegment);
    for (int i = 0; i < tmp_segments.conversion_segment(0).candidates_size();
         ++i) {
      Candidate* c =
          tmp_segments.mutable_conversion_segment(0)->mutable_candidate(i);
      if (added.contains(c->value)) {
        continue;
      }
      if (c->key.size() != target_segment->key().size()) {
        // Explicitly add suffix penalty, since the penalty is not added for non
        // end nodes.
        const int32_t suffix_penalty = segmenter_.GetSuffixPenalty(c->rid);
        c->wcost += suffix_penalty;
        c->cost += suffix_penalty;
      }

      if (!checker.IsGoodCandidate(*c)) {
        continue;
      }
      Candidate* candidate = target_segment->add_candidate();
      *candidate = *c;
      checker.AddEntry(*c);
      added.insert(c->value);
    }
  }
}

void ImmutableConverter::InsertCandidatesForPrediction(
    const ConversionOptions& options, const Lattice& lattice,
    absl::Span<const uint16_t> group, Segments* segments) const {
  const size_t max_candidates_size = options.max_conversion_candidates_size;

  if (!options.create_partial_candidates) {
    // Desktop (or physical keyboard / handwriting in Mobile)
    InsertCandidates(options, segments, lattice, group, max_candidates_size,
                     SINGLE_SEGMENT);
    return;
  }

  // Mobile
  InsertCandidatesForRealtimeWithCandidateChecker(options, lattice, group,
                                                  segments);
}

std::vector<uint16_t> ImmutableConverter::MakeGroup(
    const Segments& segments) const {
  std::vector<uint16_t> group;
  for (size_t i = 0; i < segments.segments_size(); ++i) {
    for (size_t j = 0; j < segments.segment(i).key().size(); ++j) {
      group.push_back(static_cast<uint16_t>(i));
    }
  }
  group.push_back(static_cast<uint16_t>(segments.segments_size()));
  return group;
}

bool ImmutableConverter::Convert(const ConversionOptions& options,
                                 Segments* segments, Lattice* lattice) const {
  if (segments != nullptr) {
    segments->set_jasmine_applied(false);
  }
  const bool is_prediction = (options.request_type == RequestType::PREDICTION ||
                              options.request_type == RequestType::SUGGESTION);
  const bool is_partial_prediction =
      (options.request_type == RequestType::PARTIAL_PREDICTION ||
       options.request_type == RequestType::PARTIAL_SUGGESTION);

  if (!MakeLattice(options, segments, lattice)) {
    LOG(WARNING) << "could not make lattice";
    return false;
  }

  if (is_prediction || is_partial_prediction) {
    if (TryApplyJasmineForPrediction(options, lattice, segments)) {
      return true;
    }
  }

  JasmineConversionHints jasmine_hints;
  bool jasmine_applied = false;
  if (is_prediction) {
    if (!PredictionViterbi(options, *segments, lattice)) {
      LOG(WARNING) << "prediction_viterbi failed";
      return false;
    }
  } else {
    if (!Viterbi(options, *segments, lattice)) {
      LOG(WARNING) << "viterbi failed";
      return false;
    }
    jasmine_applied = MaybeApplyJasmineConversion(options, *segments, lattice,
                                                  &jasmine_hints);
  }

  MOZC_VLOG(2) << lattice->DebugString();
  if (!MakeSegments(options, *lattice, segments,
                    jasmine_applied ? &jasmine_hints : nullptr)) {
    LOG(WARNING) << "make segments failed";
    return false;
  }
  segments->set_jasmine_applied(jasmine_applied);

  return true;
}

bool ImmutableConverter::Convert(const ConversionOptions& options,
                                 Segments* segments) const {
  if constexpr (port::IsAndroid() || port::IsWindows() || port::IsAppleBase()) {
    // These platforms run the converter persistently on the same thread. Using
    // thread_local allows the Lattice to be reused, which improves the
    // performance. It's better not to use thread_local in general case as
    // creating thread_local per thread has more performance penalty.
    // TODO(all): Re-evaluate this implementation if we run converter on
    // multi-threaded environment.
    return Convert(options, segments, &Lattice::GetThreadLocal());
  } else {
    Lattice lattice;
    return Convert(options, segments, &lattice);
  }
}

}  // namespace mozc
