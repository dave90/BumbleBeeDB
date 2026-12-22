//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// regexp_replacer.h
//
// Identification: src/include/type/regexp_replacer.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <memory>
#include <string>
#include <string_view>

namespace bumblebee {

/** The flags of `regexp_replace`, given as letters in its optional fourth argument. */
struct RegexpReplaceOptions {
  /** `g`: replace every match, not only the first. */
  bool global_{false};
  /** `i` ignores case, `c` (the default) does not. */
  bool ignore_case_{false};
  /** `s`: `.` also matches a newline. `m`, `n` and `p` select the default, where it does not. */
  bool dot_matches_newline_{false};
  /** `l`: the pattern is plain text, not a regular expression. */
  bool literal_{false};

  /**
   * @brief Read the option letters, DuckDB's set. Blanks are skipped and the last of two conflicting
   * letters wins. Throws ExecutionException for an unknown letter.
   */
  static auto Parse(const std::string &letters) -> RegexpReplaceOptions;
};

/**
 * Replaces the matches of a regular expression (RE2 syntax) in strings.
 *
 * The pattern stays compiled until a different one is set. An instance must be used by one thread
 * only: matching with a shared RE2 is safe, but every match would contend for the lock of its DFA cache.
 */
class RegexpReplacer {
 public:
  explicit RegexpReplacer(const RegexpReplaceOptions &options);
  RegexpReplacer(RegexpReplacer &&other) noexcept;
  ~RegexpReplacer();

  /** @brief Compile `pattern`, unless it is the current one. Throws ExecutionException if it is invalid. */
  void SetPattern(std::string_view pattern);

  /**
   * @brief Set the text that replaces a match.
   *
   * `\1` to `\9` stand for a capture group, `\0` for the whole match and `\\` for a backslash.
   *
   * @param replacement The text. It is not copied: it must outlive the calls to Replace().
   */
  void SetReplacement(std::string_view replacement);

  /**
   * @brief Replace the first match in `input`, or every match with the `g` option.
   *
   * As in DuckDB, a replacement that names a group the pattern does not have leaves `input` unchanged.
   * So does one with a backslash before anything but a digit or a backslash, except with the `g`
   * option: each match is then replaced by the text before that backslash.
   *
   * @return A view of the result, valid until the next call or as long as `input`.
   */
  auto Replace(std::string_view input) -> std::string_view;

 private:
  /** The compiled pattern and scratch space, kept out of this header with the RE2 types. */
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace bumblebee
