//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// regexp_replacer.cpp
//
// Identification: src/type/regexp_replacer.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "type/regexp_replacer.h"

#include <array>
#include <optional>

#include "common/exception.h"
#include "common/macros.h"
#include "fmt/format.h"
#include "re2/re2.h"

namespace bumblebee {

using bumblebee_re2::RE2;
using bumblebee_re2::StringPiece;

auto RegexpReplaceOptions::Parse(const std::string &letters) -> RegexpReplaceOptions {
  RegexpReplaceOptions options;
  for (const char letter : letters) {
    switch (letter) {
      case 'g':
        options.global_ = true;
        break;
      case 'c':
        options.ignore_case_ = false;
        break;
      case 'i':
        options.ignore_case_ = true;
        break;
      case 'l':
        options.literal_ = true;
        break;
      case 'm':
      case 'n':
      case 'p':
        options.dot_matches_newline_ = false;
        break;
      case 's':
        options.dot_matches_newline_ = true;
        break;
      case ' ':
      case '\t':
      case '\n':
        break;
      default:
        throw ExecutionException(fmt::format("unknown regular expression option '{}'", letter));
    }
  }
  return options;
}

struct RegexpReplacer::State {
  explicit State(const RegexpReplaceOptions &options) : global_(options.global_) {
    re2_options_.set_log_errors(false);
    re2_options_.set_case_sensitive(!options.ignore_case_);
    re2_options_.set_dot_nl(options.dot_matches_newline_);
    re2_options_.set_literal(options.literal_);
  }

  RE2::Options re2_options_;
  bool global_;
  std::optional<RE2> pattern_;
  StringPiece replacement_;
  /** The highest group number in `replacement_`. */
  int max_group_{0};
  /** Holds the last result, and what the last match was replaced by. Reused to save allocations. */
  std::string result_;
  std::string rewritten_;
};

RegexpReplacer::RegexpReplacer(const RegexpReplaceOptions &options) : state_(std::make_unique<State>(options)) {}
RegexpReplacer::RegexpReplacer(RegexpReplacer &&other) noexcept = default;
RegexpReplacer::~RegexpReplacer() = default;

void RegexpReplacer::SetPattern(std::string_view pattern) {
  auto &compiled = state_->pattern_;
  if (compiled.has_value() && compiled->pattern() == pattern) {
    return;
  }
  compiled.emplace(StringPiece(pattern.data(), pattern.size()), state_->re2_options_);
  if (!compiled->ok()) {
    const auto message = fmt::format("invalid regular expression '{}': {}", pattern, compiled->error());
    compiled.reset();
    throw ExecutionException(message);
  }
}

void RegexpReplacer::SetReplacement(std::string_view replacement) {
  state_->replacement_ = StringPiece(replacement.data(), replacement.size());
  state_->max_group_ = RE2::MaxSubmatch(state_->replacement_);
}

auto RegexpReplacer::Replace(std::string_view input) -> std::string_view {
  BUMBLEBEE_ASSERT(state_->pattern_.has_value(), "no pattern set");
  const auto &pattern = *state_->pattern_;
  auto &result = state_->result_;
  if (state_->max_group_ > pattern.NumberOfCapturingGroups()) {
    return input;
  }
  if (state_->global_) {
    result.assign(input);
    RE2::GlobalReplace(&result, pattern, state_->replacement_);
    return result;
  }

  // RE2::Replace() with fewer copies. A group is one digit, and group 0 is the whole match.
  std::array<StringPiece, 10> groups;
  if (!pattern.Match(StringPiece(input.data(), input.size()), 0, input.size(), RE2::UNANCHORED, groups.data(),
                     state_->max_group_ + 1)) {
    return input;
  }
  auto &rewritten = state_->rewritten_;
  rewritten.clear();
  if (!pattern.Rewrite(&rewritten, state_->replacement_, groups.data(), state_->max_group_ + 1)) {
    return input;
  }
  const auto match_start = static_cast<size_t>(groups[0].data() - input.data());
  if (groups[0].size() == input.size()) {
    return rewritten;  // the whole input matched
  }
  result.assign(input.substr(0, match_start));
  result.append(rewritten);
  result.append(input.substr(match_start + groups[0].size()));
  return result;
}

}  // namespace bumblebee
