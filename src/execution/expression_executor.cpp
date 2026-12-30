//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// expression_executor.cpp
//
// Identification: src/execution/expression_executor.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/expression_executor.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/exception.h"
#include "common/numeric_utils.h"
#include "execution/expressions/arithmetic_expression.h"
#include "execution/expressions/case_expression.h"
#include "execution/expressions/cast_expression.h"
#include "execution/expressions/column_value_expression.h"
#include "execution/expressions/comparison_expression.h"
#include "execution/expressions/constant_value_expression.h"
#include "execution/expressions/date_part_expression.h"
#include "execution/expressions/date_trunc_expression.h"
#include "execution/expressions/in_expression.h"
#include "execution/expressions/is_null_expression.h"
#include "execution/expressions/like_expression.h"
#include "execution/expressions/logic_expression.h"
#include "execution/expressions/regexp_replace_expression.h"
#include "execution/expressions/string_expression.h"
#include "execution/expressions/to_timestamp_expression.h"
#include "type/value.h"
#include "type/vector/operations/unary_execution.h"
#include "type/vector/operations/vector_operations.h"

namespace bumblebee {

/** @brief Cast `v` to `target` if its physical type differs; otherwise move it through untouched. */
static auto CastIfNeeded(Vector v, const LogicalType &target, idx_t count) -> Vector {
  if (v.GetLogicalType().GetPhysicalType() == target.GetPhysicalType()) {
    return v;
  }
  if (v.GetVectorType() == VectorType::CONSTANT_VECTOR) {
    // A literal is cast again for every chunk: make room for its one value, not for a chunk of them.
    Vector out(target, 1);
    VectorOperations::Cast(v, out, 1);
    out.SetVectorType(VectorType::CONSTANT_VECTOR);
    return out;
  }
  Vector out(target);
  VectorOperations::Cast(v, out, count);
  return out;
}

/** @brief Bring the backing integers of `v`, `source_scale` digits after the point, to the DECIMAL type `target`. */
template <class T>
static auto RescaleForComparison(Vector &v, int source_scale, const LogicalType &target, idx_t count) -> Vector {
  const int64_t factor = NumericHelper::POWERS_OF_TEN[target.GetDecimalData().scale_ - source_scale];
  const int64_t bound = std::numeric_limits<int64_t>::max() / factor;
  const bool constant = v.GetVectorType() == VectorType::CONSTANT_VECTOR;
  Vector out = constant ? Vector(target, 1) : Vector(target);
  UnaryExecution::Execute<T, int64_t>(v, out, constant ? 1 : count, [factor, bound](T value) {
    if (std::cmp_greater(value, bound)) {
      return std::numeric_limits<int64_t>::max();
    }
    if (std::cmp_less(value, -bound)) {
      return std::numeric_limits<int64_t>::min();
    }
    return static_cast<int64_t>(value) * factor;
  });
  return out;
}

/**
 * @brief Bring one side of a comparison to the common type of both.
 *
 * A DECIMAL is a scaled integer: the same bytes are another number at another scale, or as an integer, so its
 * physical type does not say whether a cast is needed. A number too large for the common scale becomes the
 * largest integer (or the smallest). It then compares as it should, because the other side is a DECIMAL that
 * keeps its scale, and those have at most 18 digits.
 */
static auto CastForComparison(Vector v, const LogicalType &target, idx_t count) -> Vector {
  const auto source = v.GetLogicalType();
  const bool from_decimal = source.GetTypeId() == LogicalTypeId::DECIMAL;
  const int source_scale = from_decimal ? source.GetDecimalData().scale_ : 0;
  if (target.GetTypeId() != LogicalTypeId::DECIMAL || !source.IsNumeric() ||
      (from_decimal && source_scale == target.GetDecimalData().scale_ &&
       source.GetPhysicalType() == target.GetPhysicalType())) {
    return CastIfNeeded(std::move(v), target, count);
  }
  // The common type of a DECIMAL and another number is a DECIMAL only for integers, and always the widest one.
  switch (source.GetPhysicalType()) {
    case PhysicalType::TINYINT:
      return RescaleForComparison<int8_t>(v, source_scale, target, count);
    case PhysicalType::SMALLINT:
      return RescaleForComparison<int16_t>(v, source_scale, target, count);
    case PhysicalType::INTEGER:
      return RescaleForComparison<int32_t>(v, source_scale, target, count);
    case PhysicalType::BIGINT:
      return RescaleForComparison<int64_t>(v, source_scale, target, count);
    case PhysicalType::UTINYINT:
      return RescaleForComparison<uint8_t>(v, source_scale, target, count);
    case PhysicalType::USMALLINT:
      return RescaleForComparison<uint16_t>(v, source_scale, target, count);
    case PhysicalType::UINTEGER:
      return RescaleForComparison<uint32_t>(v, source_scale, target, count);
    case PhysicalType::UBIGINT:
      return RescaleForComparison<uint64_t>(v, source_scale, target, count);
    default:
      return CastIfNeeded(std::move(v), target, count);
  }
}

/** @brief Run the comparison `t` over `left`/`right`, filling `true_sel` with matching rows.
 * `sel` restricts the tested rows (nullptr = all of [0, count)); the emitted entries are original
 * row indexes, so successive comparisons can chain through their predecessors' output. */
static auto RunCompare(ComparisonType t, Vector &left, Vector &right, const SelectionVector *sel, idx_t count,
                       SelectionVector *true_sel) -> idx_t {
  switch (t) {
    case ComparisonType::Equal:
      return VectorOperations::Equals(left, right, sel, count, true_sel);
    case ComparisonType::NotEqual:
      return VectorOperations::NotEquals(left, right, sel, count, true_sel);
    case ComparisonType::LessThan:
      return VectorOperations::LessThan(left, right, sel, count, true_sel);
    case ComparisonType::LessThanOrEqual:
      return VectorOperations::LessThanEquals(left, right, sel, count, true_sel);
    case ComparisonType::GreaterThan:
      return VectorOperations::GreaterThan(left, right, sel, count, true_sel);
    case ComparisonType::GreaterThanOrEqual:
      return VectorOperations::GreaterThanEquals(left, right, sel, count, true_sel);
  }
  throw NotImplementedException("ExpressionExecutor: unsupported comparison type");
}

/** @brief Flatten an AND tree into comparison leaves. False iff any leaf is not a comparison. */
static auto CollectComparisonConjuncts(const AbstractExpression &expr, std::vector<const ComparisonExpression *> &out)
    -> bool {
  if (const auto *cmp = dynamic_cast<const ComparisonExpression *>(&expr)) {
    out.push_back(cmp);
    return true;
  }
  if (const auto *logic = dynamic_cast<const LogicExpression *>(&expr);
      logic != nullptr && logic->logic_type_ == LogicType::And) {
    return CollectComparisonConjuncts(*logic->children_[0], out) &&
           CollectComparisonConjuncts(*logic->children_[1], out);
  }
  return false;
}

/** @brief A freshly allocated FLAT boolean (UTINYINT) vector of `count` rows set to 0/1 from `true_sel`. */
static auto BoolVectorFromSelection(const SelectionVector &true_sel, idx_t true_count, idx_t count) -> Vector {
  Vector result{LogicalType(LogicalTypeId::BOOLEAN)};
  auto *data = FlatVector::GetData<uint8_t>(result);
  std::memset(data, 0, count * sizeof(uint8_t));
  for (idx_t i = 0; i < true_count; i++) {
    data[true_sel.GetIndex(i)] = 1;
  }
  return result;
}

/** @brief Run the arithmetic op `t` over `left`/`right` (both already at the result type) into `result`. */
static void RunArithmetic(ArithmeticType t, Vector &left, Vector &right, Vector &result, idx_t count) {
  switch (t) {
    case ArithmeticType::Plus:
      VectorOperations::Sum(left, right, result, count);
      return;
    case ArithmeticType::Minus:
      VectorOperations::Difference(left, right, result, count);
      return;
    case ArithmeticType::Multiply:
      VectorOperations::Dot(left, right, result, count);
      return;
    case ArithmeticType::Divide:
      VectorOperations::Division(left, right, result, count);
      return;
  }
  throw NotImplementedException("ExpressionExecutor: unsupported arithmetic type");
}

/** @brief Make the rows of the flat `result` NULL where `operand` is NULL. */
static void PropagateNulls(Vector &operand, idx_t count, Vector &result) {
  VectorData data;
  operand.Orrify(count, data);
  if (data.validity_->AllValid()) {
    return;
  }
  for (idx_t i = 0; i < count; i++) {
    if (!data.validity_->RowIsValid(data.sel_->GetIndex(i))) {
      result.SetInvalid(i);
    }
  }
}

/**
 * @brief Combine two boolean vectors with AND/OR into a fresh boolean vector.
 *
 * SQL's three-valued logic: a side that decides alone (false for AND, true for OR) does so whatever
 * the other is; otherwise a NULL on either side makes the result NULL. When neither side carries a
 * validity mask (the common case) the loop is a pure bitwise combine over two contiguous byte arrays,
 * with the AND/OR choice hoisted out so that the compiler can auto-vectorize it.
 */
static auto RunLogic(LogicType t, Vector &left, Vector &right, idx_t count) -> Vector {
  left.Normalify(count);
  right.Normalify(count);
  const auto *ld = FlatVector::GetData<uint8_t>(left);
  const auto *rd = FlatVector::GetData<uint8_t>(right);
  Vector result{LogicalType(LogicalTypeId::BOOLEAN)};
  auto *out = FlatVector::GetData<uint8_t>(result);

  if (left.Validity().AllValid() && right.Validity().AllValid()) {
    // Fast path: no NULLs on either side, so a contiguous branchless bitwise combine — vectorizable and
    // cache-friendly (both inputs and the output are swept linearly, once).
    if (t == LogicType::And) {
      for (idx_t i = 0; i < count; i++) {
        out[i] = static_cast<uint8_t>((ld[i] != 0) & (rd[i] != 0));
      }
    } else {
      for (idx_t i = 0; i < count; i++) {
        out[i] = static_cast<uint8_t>((ld[i] != 0) | (rd[i] != 0));
      }
    }
    return result;
  }

  const bool decisive = t == LogicType::Or;  // the value that settles the result on its own
  for (idx_t i = 0; i < count; i++) {
    const bool left_valid = left.RowIsValid(i);
    const bool right_valid = right.RowIsValid(i);
    if ((left_valid && (ld[i] != 0) == decisive) || (right_valid && (rd[i] != 0) == decisive)) {
      out[i] = static_cast<uint8_t>(decisive);
    } else {
      out[i] = static_cast<uint8_t>(!decisive);
      if (!left_valid || !right_valid) {
        out[i] = 0;
        result.SetInvalid(i);
      }
    }
  }
  return result;
}

/** @brief Apply the string transform `t` (upper/lower) per row through Value; NULLs pass through. */
static auto RunString(StringExpressionType t, Vector &arg, idx_t count) -> Vector {
  arg.Normalify(count);
  Vector result{LogicalType(LogicalTypeId::STRING)};

  // Select the per-character transform once, from the expression type.
  bool to_upper = false;
  switch (t) {
    case StringExpressionType::Upper:
      to_upper = true;
      break;
    case StringExpressionType::Lower:
      to_upper = false;
      break;
    case StringExpressionType::Length:
      UNREACHABLE("length has its own kernel");
  }

  for (idx_t i = 0; i < count; i++) {
    Value v = arg.GetValue(i);
    if (v.IsNull()) {
      result.SetValue(i, Value::Null(LogicalType(LogicalTypeId::STRING)));
      continue;
    }
    std::string s = v.GetString();
    for (auto &ch : s) {
      const auto uch = static_cast<unsigned char>(ch);
      ch = to_upper ? static_cast<char>(std::toupper(uch)) : static_cast<char>(std::tolower(uch));
    }
    result.SetValue(i, Value(std::move(s)));
  }
  return result;
}

/** @brief SQL LIKE match: `%` matches any run of bytes (incl. none), `_` any single byte, the rest
 * literally. Iterative with `%` backtracking — O(slen * plen) worst case, no allocation. */
static auto LikeMatch(const char *s, size_t slen, const char *p, size_t plen) -> bool {
  size_t si = 0;
  size_t pi = 0;
  size_t star_pi = std::string::npos;  // last '%' position in the pattern, for backtracking
  size_t star_si = 0;                  // where in the string that '%' started matching
  while (si < slen) {
    // '%' must be dispatched as a wildcard BEFORE the literal-byte compare: a literal '%' in the
    // data aligned with a pattern '%' would otherwise satisfy `p[pi] == s[si]` and be consumed as
    // a literal match, never registering the wildcard (the string is full of '%' escapes in URLs).
    if (pi < plen && p[pi] == '%') {
      star_pi = pi++;
      star_si = si;
    } else if (pi < plen && (p[pi] == '_' || p[pi] == s[si])) {
      si++;
      pi++;
    } else if (star_pi != std::string::npos) {
      pi = star_pi + 1;  // the last '%' absorbs one more string byte and we retry
      si = ++star_si;
    } else {
      return false;
    }
  }
  while (pi < plen && p[pi] == '%') {
    pi++;  // trailing '%'s match the empty remainder
  }
  return pi == plen;
}

/** @brief First occurrence of `needle` in `hay`, or nullptr: memchr to each candidate first byte,
 * then memcmp of the rest (the same strategy as DuckDB's `contains`). `nlen` must be > 0. */
static auto FindBytes(const char *hay, size_t hlen, const char *needle, size_t nlen) -> const char * {
  if (nlen > hlen) {
    return nullptr;
  }
  const char *end = hay + (hlen - nlen) + 1;  // one past the last possible start
  const char first = needle[0];
  for (const char *cur = hay; cur < end;) {
    const auto *hit = static_cast<const char *>(std::memchr(cur, first, static_cast<size_t>(end - cur)));
    if (hit == nullptr) {
      return nullptr;
    }
    if (std::memcmp(hit + 1, needle + 1, nlen - 1) == 0) {
      return hit;
    }
    cur = hit + 1;
  }
  return nullptr;
}

/**
 * @brief A LIKE pattern with no `_`, compiled once per call: the literal pieces between `%`s, and
 * whether the first/last piece is anchored to the string's start/end (no leading/trailing `%`).
 *
 * Such a pattern matches iff the anchored pieces are a prefix/suffix and the others occur in order
 * between them — leftmost-first search is exact for `%`-only patterns, so no backtracking is
 * needed. This is the common shape (`'%google%'`, `'abc%'`, `'%.com'`), and turns the per-row cost
 * from a byte-at-a-time backtracking walk into one substring search per piece.
 */
struct PercentOnlyLike {
  bool anchored_start_{false};
  bool anchored_end_{false};
  std::vector<std::string_view> parts_;

  /** @return False when the pattern has a `_` (the general matcher then handles it). */
  auto Compile(const char *p, size_t plen) -> bool {
    if (std::memchr(p, '_', plen) != nullptr) {
      return false;
    }
    anchored_start_ = plen == 0 || p[0] != '%';
    anchored_end_ = plen == 0 || p[plen - 1] != '%';
    size_t start = 0;
    for (size_t i = 0; i <= plen; i++) {
      if (i == plen || p[i] == '%') {
        if (i > start) {
          parts_.emplace_back(p + start, i - start);
        }
        start = i + 1;
      }
    }
    return true;
  }

  [[nodiscard]] auto Match(const char *s, size_t slen) const -> bool {
    if (parts_.empty()) {
      return !(anchored_start_ && anchored_end_) || slen == 0;  // '%...%' matches all; '' only ''
    }
    if (anchored_start_ && anchored_end_ && parts_.size() == 1) {
      return slen == parts_[0].size() && std::memcmp(s, parts_[0].data(), slen) == 0;
    }
    size_t pos = 0;
    size_t end = slen;
    size_t first = 0;
    size_t last = parts_.size();
    if (anchored_start_) {
      const auto &pre = parts_[0];
      if (slen < pre.size() || std::memcmp(s, pre.data(), pre.size()) != 0) {
        return false;
      }
      pos = pre.size();
      first = 1;
    }
    if (anchored_end_) {
      const auto &suf = parts_[last - 1];
      if (end - pos < suf.size() || std::memcmp(s + end - suf.size(), suf.data(), suf.size()) != 0) {
        return false;
      }
      end -= suf.size();
      last--;
    }
    for (size_t k = first; k < last; k++) {
      const auto &part = parts_[k];
      const char *hit = FindBytes(s + pos, end - pos, part.data(), part.size());
      if (hit == nullptr) {
        return false;
      }
      pos = static_cast<size_t>(hit - s) + part.size();
    }
    return true;
  }
};

/** @brief Evaluate `input [NOT] LIKE pattern` -> BOOLEAN. Reads both string operands through
 * Orrify so any encoding (flat, dictionary, constant, sequence) is handled by one loop; a NULL
 * operand yields NULL. */
static auto RunLike(bool negated, Vector &input, Vector &pattern, idx_t count) -> Vector {
  VectorData in;
  VectorData pat;
  input.Orrify(count, in);
  pattern.Orrify(count, pat);
  const auto *in_strs = reinterpret_cast<const string_t *>(in.data_);
  const auto *pat_strs = reinterpret_cast<const string_t *>(pat.data_);

  Vector result{LogicalType(LogicalTypeId::BOOLEAN)};
  auto *out = FlatVector::GetData<uint8_t>(result);

  // A constant pattern without `_` (the usual case) is compiled once and matched by substring search.
  PercentOnlyLike fast;
  if (pattern.GetVectorType() == VectorType::CONSTANT_VECTOR && !ConstantVector::IsNull(pattern) &&
      fast.Compile(pat_strs[0].GetDataUnsafe(), pat_strs[0].Size())) {
    for (idx_t i = 0; i < count; i++) {
      const auto irow = in.sel_->GetIndex(i);
      if (!in.validity_->RowIsValid(irow)) {
        out[i] = 0;
        result.SetInvalid(i);
        continue;
      }
      const auto &s = in_strs[irow];
      out[i] = static_cast<uint8_t>((fast.Match(s.GetDataUnsafe(), s.Size()) != negated) ? 1 : 0);
    }
    return result;
  }

  for (idx_t i = 0; i < count; i++) {
    const auto irow = in.sel_->GetIndex(i);
    const auto prow = pat.sel_->GetIndex(i);
    if (!in.validity_->RowIsValid(irow) || !pat.validity_->RowIsValid(prow)) {
      out[i] = 0;
      result.SetInvalid(i);
      continue;
    }
    const auto &s = in_strs[irow];
    const auto &p = pat_strs[prow];
    const bool matched = LikeMatch(s.GetDataUnsafe(), s.Size(), p.GetDataUnsafe(), p.Size());
    out[i] = static_cast<uint8_t>((matched != negated) ? 1 : 0);
  }
  return result;
}

/** The longest IN list of strings that is compared item by item: beyond it a hash lookup is cheaper. */
static constexpr size_t MAX_COMPARED_STRINGS = 8;

/** @brief True for the integer-backed physical types, whose `<` ordering agrees with `==` — so a
 * sorted list can answer membership by binary search. Floats are excluded (NaN has no total order)
 * and so are the variable-length types. DATE/TIMESTAMP/DECIMAL ride along on their integer
 * representation, which the cast to the comparison's common type has already normalized. */
static auto IsBinarySearchable(PhysicalType ptype) -> bool {
  switch (ptype) {
    case PhysicalType::TINYINT:
    case PhysicalType::SMALLINT:
    case PhysicalType::INTEGER:
    case PhysicalType::BIGINT:
    case PhysicalType::UTINYINT:
    case PhysicalType::USMALLINT:
    case PhysicalType::UINTEGER:
    case PhysicalType::UBIGINT:
      return true;
    default:
      return false;
  }
}

/** @brief Sort the raw `count` values of type T held in `bytes`. */
template <class T>
static void SortRawValues(std::vector<uint8_t> &bytes, idx_t count) {
  auto *values = reinterpret_cast<T *>(bytes.data());
  std::sort(values, values + count);
}

/** @brief `tested [NOT] IN (<constants>)`; `contains` looks one value of type T up in the list. */
template <class T, class Contains>
static auto ProbeIn(bool negated, VectorData &tv, bool list_has_null, idx_t count, Contains contains) -> Vector {
  const auto *data = reinterpret_cast<const T *>(tv.data_);

  Vector result{LogicalType(LogicalTypeId::BOOLEAN)};
  auto *out = FlatVector::GetData<uint8_t>(result);
  for (idx_t i = 0; i < count; i++) {
    const idx_t idx = tv.sel_->GetIndex(i);
    const bool matched = tv.validity_->RowIsValid(idx) && contains(data[idx]);
    if (!matched && (list_has_null || !tv.validity_->RowIsValid(idx))) {
      // A non-match that involved a NULL is NULL for both polarities, not false.
      out[i] = 0;
      result.SetInvalid(i);
      continue;
    }
    out[i] = static_cast<uint8_t>(matched != negated);
  }
  return result;
}

/** @brief `ProbeIn` over a sorted list of integers, one binary search per row. */
template <class T>
static auto ProbeSortedIn(bool negated, VectorData &tv, const uint8_t *bytes, idx_t list_count, bool list_has_null,
                          idx_t count) -> Vector {
  const auto *values = reinterpret_cast<const T *>(bytes);
  const auto *end = values + list_count;
  return ProbeIn<T>(negated, tv, list_has_null, count, [&](T value) { return std::binary_search(values, end, value); });
}

/**
 * @brief Evaluate `tested [NOT] IN (list...)` -> BOOLEAN. Each item and `tested` are brought to their common type.
 *
 * SQL three-valued semantics: a match wins outright (IN is true, NOT IN false); a non-match that
 * involved a NULL (the tested value or any list element) is NULL for BOTH polarities.
 */
static auto RunIn(bool negated, Vector &tested, std::vector<Vector> &list, idx_t count) -> Vector {
  VectorData tv;
  tested.Orrify(count, tv);

  std::vector<uint8_t> matched(count, 0);
  std::vector<uint8_t> null_seen(count, 0);
  for (idx_t i = 0; i < count; i++) {
    null_seen[i] = static_cast<uint8_t>(!tv.validity_->RowIsValid(tv.sel_->GetIndex(i)));
  }

  SelectionVector true_sel(count == 0 ? 1 : count);
  for (auto &item : list) {
    const auto common = LogicalType::CommonType(tested.GetLogicalType(), item.GetLogicalType());
    Vector left = CastForComparison(Vector(tested), common, count);
    Vector right = CastForComparison(Vector(item), common, count);
    const idx_t true_count = common.GetTypeId() == LogicalTypeId::UNKNOWN
                                 ? 0  // two untyped NULLs
                                 : VectorOperations::Equals(left, right, nullptr, count, &true_sel);
    for (idx_t j = 0; j < true_count; j++) {
      matched[true_sel.GetIndex(j)] = 1;
    }
    VectorData iv;
    item.Orrify(count, iv);
    if (!iv.validity_->AllValid()) {
      for (idx_t i = 0; i < count; i++) {
        null_seen[i] |= static_cast<uint8_t>(!iv.validity_->RowIsValid(iv.sel_->GetIndex(i)));
      }
    }
  }

  Vector result{LogicalType(LogicalTypeId::BOOLEAN)};
  auto *out = FlatVector::GetData<uint8_t>(result);
  for (idx_t i = 0; i < count; i++) {
    if (matched[i] == 0 && null_seen[i] != 0) {
      out[i] = 0;
      result.SetInvalid(i);
    } else {
      out[i] = static_cast<uint8_t>((matched[i] != 0) != negated);
    }
  }
  return result;
}

auto ExpressionExecutor::Evaluate(const AbstractExpression &expr, DataChunk &input, idx_t count) -> Vector {
  // Column reference: zero-copy view onto the input column.
  if (const auto *col = dynamic_cast<const ColumnValueExpression *>(&expr)) {
    return Vector(input.data_[col->GetColIdx()]);
  }

  // Constant: a CONSTANT_VECTOR broadcasting the literal.
  if (const auto *cst = dynamic_cast<const ConstantValueExpression *>(&expr)) {
    return Vector(cst->val_);
  }

  // Arithmetic: evaluate both sides, cast to the result type, run the vectorized kernel.
  if (const auto *arith = dynamic_cast<const ArithmeticExpression *>(&expr)) {
    const LogicalType rtype = arith->GetReturnType().GetType();
    Vector left = CastIfNeeded(Evaluate(*arith->children_[0], input, count), rtype, count);
    Vector right = CastIfNeeded(Evaluate(*arith->children_[1], input, count), rtype, count);
    Vector result(rtype);
    RunArithmetic(arith->compute_type_, left, right, result, count);
    return result;
  }

  // Cast: evaluate the child, then materialize it at the target type (no-op when already that type).
  if (const auto *cast = dynamic_cast<const CastExpression *>(&expr)) {
    Vector child = Evaluate(*cast->children_[0], input, count);
    const auto target = cast->GetReturnType().GetType();
    if (!cast->strict_) {
      const auto source = child.GetLogicalType();
      if (cast->for_comparison_ && source.IsNumeric() && target.GetTypeId() == LogicalTypeId::DECIMAL) {
        return CastForComparison(std::move(child), target, count);
      }
      if (source != target &&
          (source.GetTypeId() == LogicalTypeId::DECIMAL || target.GetTypeId() == LogicalTypeId::DECIMAL)) {
        // Two types of the same width still differ in scale: 1.00 is stored as 100.
        Vector out(target);
        VectorOperations::Cast(child, out, count);
        return out;
      }
      return CastIfNeeded(std::move(child), target, count);
    }
    // Explicit SQL CAST: run the try-cast kernels and ERROR on a failed row (the implicit path
    // above silently NULLs it). Same-type casts still pass through, but the result always
    // carries the TARGET logical type (e.g. BIGINT -> TIMESTAMP shares a physical int64).
    if (child.GetLogicalType() == target) {
      return child;
    }
    Vector out(target);
    std::string error;
    if (!VectorOperations::TryCast(child, out, count, &error)) {
      throw ExecutionException(fmt::format("CAST to {} failed: {}", target.ToString(),
                                           error.empty() ? "value out of range or malformed" : error));
    }
    return out;
  }

  // IS [NOT] NULL: a boolean read straight off the child's validity mask — the one predicate that
  // can select NULL rows (a comparison against NULL yields NULL and matches nothing).
  if (const auto *is_null = dynamic_cast<const IsNullExpression *>(&expr)) {
    Vector child = Evaluate(*is_null->children_[0], input, count);
    VectorData vdata;
    child.Orrify(count, vdata);
    Vector result{LogicalType(LogicalTypeId::BOOLEAN)};
    auto *out = FlatVector::GetData<uint8_t>(result);
    for (idx_t i = 0; i < count; i++) {
      const auto row = vdata.sel_->GetIndex(i);
      const bool row_is_null = !vdata.validity_->RowIsValid(row);
      out[i] = static_cast<uint8_t>(row_is_null != is_null->negated_ ? 1 : 0);
    }
    return result;
  }

  // Comparison: evaluate both sides at a common type, produce a boolean vector, NULL where a side is.
  if (const auto *cmp = dynamic_cast<const ComparisonExpression *>(&expr)) {
    Vector left0 = Evaluate(*cmp->children_[0], input, count);
    Vector right0 = Evaluate(*cmp->children_[1], input, count);
    const LogicalType common = LogicalType::CommonType(left0.GetLogicalType(), right0.GetLogicalType());
    Vector left = CastForComparison(std::move(left0), common, count);
    Vector right = CastForComparison(std::move(right0), common, count);
    if (common.GetTypeId() == LogicalTypeId::UNKNOWN) {
      return Vector(Value::Null(LogicalType(LogicalTypeId::BOOLEAN)));  // two untyped NULLs
    }
    SelectionVector true_sel(count == 0 ? 1 : count);
    idx_t true_count = RunCompare(cmp->comp_type_, left, right, nullptr, count, &true_sel);
    Vector result = BoolVectorFromSelection(true_sel, true_count, count);
    PropagateNulls(left, count, result);
    PropagateNulls(right, count, result);
    return result;
  }

  // Logic: both sides are boolean vectors; combine element-wise.
  if (const auto *logic = dynamic_cast<const LogicExpression *>(&expr)) {
    Vector left = Evaluate(*logic->children_[0], input, count);
    Vector right = Evaluate(*logic->children_[1], input, count);
    return RunLogic(logic->logic_type_, left, right, count);
  }

  // LIKE / NOT LIKE: evaluate both sides to strings, then match per row -> boolean.
  if (const auto *like = dynamic_cast<const LikeExpression *>(&expr)) {
    Vector s = Evaluate(*like->children_[0], input, count);
    Vector p = Evaluate(*like->children_[1], input, count);
    return RunLike(like->negated_, s, p, count);
  }

  // [NOT] IN over a value list: evaluate every operand at a common type, then one membership pass.
  if (const auto *in = dynamic_cast<const InExpression *>(&expr)) {
    const auto &prepared = GetInList(*in);
    const auto &common = prepared.common_;
    if (common.GetTypeId() == LogicalTypeId::UNKNOWN) {
      return Vector(Value::Null(LogicalType(LogicalTypeId::BOOLEAN)));  // nothing but untyped NULLs
    }
    // Not to a scale that a third operand asks for: two different DECIMALs may both be too large for it.
    const bool pairwise = !prepared.searchable_ && common.GetTypeId() == LogicalTypeId::DECIMAL;
    const auto cast_unless_pairwise = [&](Vector v) {
      return pairwise ? std::move(v) : CastForComparison(std::move(v), common, count);
    };
    Vector tested = cast_unless_pairwise(Evaluate(*in->children_[0], input, count));
    // A list of constants is prepared once and then searched: the general kernel below costs one
    // full-chunk Equals PER list element, on every chunk.
    if (prepared.searchable_) {
      VectorData tv;
      tested.Orrify(count, tv);
      const auto *bytes = prepared.sorted_.data();
      switch (common.GetPhysicalType()) {
        case PhysicalType::STRING:
          return ProbeIn<string_t>(in->negated_, tv, prepared.has_null_, count, [&](const string_t &str) {
            return prepared.strings_.contains(std::string_view(str.GetDataUnsafe(), str.Size()));
          });
        case PhysicalType::TINYINT:
          return ProbeSortedIn<int8_t>(in->negated_, tv, bytes, prepared.count_, prepared.has_null_, count);
        case PhysicalType::SMALLINT:
          return ProbeSortedIn<int16_t>(in->negated_, tv, bytes, prepared.count_, prepared.has_null_, count);
        case PhysicalType::INTEGER:
          return ProbeSortedIn<int32_t>(in->negated_, tv, bytes, prepared.count_, prepared.has_null_, count);
        case PhysicalType::BIGINT:
          return ProbeSortedIn<int64_t>(in->negated_, tv, bytes, prepared.count_, prepared.has_null_, count);
        case PhysicalType::UTINYINT:
          return ProbeSortedIn<uint8_t>(in->negated_, tv, bytes, prepared.count_, prepared.has_null_, count);
        case PhysicalType::USMALLINT:
          return ProbeSortedIn<uint16_t>(in->negated_, tv, bytes, prepared.count_, prepared.has_null_, count);
        case PhysicalType::UINTEGER:
          return ProbeSortedIn<uint32_t>(in->negated_, tv, bytes, prepared.count_, prepared.has_null_, count);
        default:
          return ProbeSortedIn<uint64_t>(in->negated_, tv, bytes, prepared.count_, prepared.has_null_, count);
      }
    }
    std::vector<Vector> items;
    items.reserve(in->children_.size() - 1);
    for (size_t i = 1; i < in->children_.size(); i++) {
      items.push_back(cast_unless_pairwise(Evaluate(*in->children_[i], input, count)));
    }
    return RunIn(in->negated_, tested, items, count);
  }

  if (const auto *case_expr = dynamic_cast<const CaseExpression *>(&expr)) {
    return EvaluateCase(*case_expr, input, count);
  }

  // String functions: length is a kernel; upper/lower have none yet, so they fall back to a correct
  // per-row pass through Value.
  if (const auto *str = dynamic_cast<const StringExpression *>(&expr)) {
    Vector arg = Evaluate(*str->children_[0], input, count);
    if (str->expr_type_ == StringExpressionType::Length) {
      Vector result(str->GetReturnType().GetType());
      VectorOperations::StringLength(arg, result, count);
      return result;
    }
    return RunString(str->expr_type_, arg, count);
  }

  // Date/time functions: one kernel call each, with the unit already resolved by the planner.
  if (const auto *part = dynamic_cast<const DatePartExpression *>(&expr)) {
    Vector arg = Evaluate(*part->children_[0], input, count);
    Vector result(part->GetReturnType().GetType());
    VectorOperations::ExtractDatePart(part->part_, arg, result, count);
    return result;
  }
  if (const auto *trunc = dynamic_cast<const DateTruncExpression *>(&expr)) {
    Vector arg = Evaluate(*trunc->children_[0], input, count);
    Vector result(trunc->GetReturnType().GetType());
    VectorOperations::TruncateToDatePart(trunc->unit_, arg, result, count);
    return result;
  }
  if (const auto *to_ts = dynamic_cast<const ToTimestampExpression *>(&expr)) {
    Vector arg = Evaluate(*to_ts->children_[0], input, count);
    Vector result(to_ts->GetReturnType().GetType());
    VectorOperations::EpochSecondsToTimestamp(arg, result, count);
    return result;
  }
  if (const auto *regexp = dynamic_cast<const RegexpReplaceExpression *>(&expr)) {
    Vector str = Evaluate(*regexp->children_[0], input, count);
    Vector pattern = Evaluate(*regexp->children_[1], input, count);
    Vector replacement = Evaluate(*regexp->children_[2], input, count);
    Vector result(regexp->GetReturnType().GetType());
    auto &replacer = regexp_replacers_.try_emplace(regexp, regexp->options_).first->second;
    VectorOperations::RegexpReplace(replacer, str, pattern, replacement, result, count);
    return result;
  }

  throw NotImplementedException("ExpressionExecutor: unsupported expression type");
}

/** @brief Add the input columns `expr` reads to `out`, once each. */
static void CollectColumns(const AbstractExpression &expr, std::vector<idx_t> &out) {
  if (const auto *col = dynamic_cast<const ColumnValueExpression *>(&expr)) {
    if (std::find(out.begin(), out.end(), col->GetColIdx()) == out.end()) {
      out.push_back(col->GetColIdx());
    }
  }
  for (const auto &child : expr.children_) {
    CollectColumns(*child, out);
  }
}

/** @brief Is `expr` a column or a constant, i.e. free to evaluate over any row and unable to fail? */
static auto IsColumnOrConstant(const AbstractExpression &expr) -> bool {
  return dynamic_cast<const ColumnValueExpression *>(&expr) != nullptr ||
         dynamic_cast<const ConstantValueExpression *>(&expr) != nullptr;
}

/** @brief Make `view` the given rows of `input`, with only `columns` filled in. */
static void FillView(DataChunk &view, DataChunk &input, const std::vector<idx_t> &columns, const SelectionVector &rows,
                     idx_t count) {
  SelCache cache;  // columns under one dictionary (a join's output) share the composed selection
  for (const auto c : columns) {
    view.data_[c].Reference(input.data_[c]);
    view.data_[c].Slice(rows, count, cache);
  }
  view.SetCardinality(count);
}

/** @brief Drop the view's references: the operators below reuse their buffers only when nobody holds them. */
static void ReleaseView(DataChunk &view, const std::vector<idx_t> &columns) {
  for (const auto c : columns) {
    view.data_[c].Reference(Vector(view.data_[c].GetLogicalType(), nullptr));
  }
}

/** @brief Has every value of type `from` a counterpart in `to`? May say no when it has. */
static auto CastNeverFails(const LogicalType &from, const LogicalType &to) -> bool {
  const auto is_one_of = [&from](std::initializer_list<LogicalTypeId> ids) {
    return std::find(ids.begin(), ids.end(), from.GetTypeId()) != ids.end();
  };
  switch (to.GetTypeId()) {
    case LogicalTypeId::STRING:
      return true;
    case LogicalTypeId::BOOLEAN:
    case LogicalTypeId::DOUBLE:
      return from.IsNumeric();
    case LogicalTypeId::BIGINT:
      return is_one_of({LogicalTypeId::BOOLEAN, LogicalTypeId::TINYINT, LogicalTypeId::SMALLINT, LogicalTypeId::INTEGER,
                        LogicalTypeId::UTINYINT, LogicalTypeId::USMALLINT, LogicalTypeId::UINTEGER});
    case LogicalTypeId::INTEGER:
      return is_one_of({LogicalTypeId::BOOLEAN, LogicalTypeId::TINYINT, LogicalTypeId::SMALLINT,
                        LogicalTypeId::UTINYINT, LogicalTypeId::USMALLINT});
    default:
      return false;
  }
}

/** @brief Does `expr` itself, whatever its children do, fail on some values it may read? */
static auto IsFailingCast(const AbstractExpression &expr) -> bool {
  const auto *cast = dynamic_cast<const CastExpression *>(&expr);
  // The exact half of CompareExactly turns a bad string into a NULL. It counts as failing, or it would run first and
  // drop the row before the other half reports the error.
  if (cast == nullptr || (!cast->strict_ && !cast->for_comparison_) ||
      CastNeverFails(cast->children_[0]->GetReturnType().GetType(), cast->GetReturnType().GetType())) {
    return false;
  }
  std::vector<idx_t> columns;
  CollectColumns(expr, columns);
  return !columns.empty();  // a cast of constants fails on every row or on none
}

auto ExpressionExecutor::CanFailOnARow(const AbstractExpression &expr) -> bool {
  return IsFailingCast(expr) || std::any_of(expr.children_.begin(), expr.children_.end(),
                                            [](const auto &child) { return CanFailOnARow(*child); });
}

auto ExpressionExecutor::MarkFailing(const AbstractExpression &expr) -> bool {
  bool fails = IsFailingCast(expr);
  for (const auto &child : expr.children_) {
    fails |= MarkFailing(*child);
  }
  if (fails) {
    failing_.insert(&expr);
  }
  return fails;
}

auto ExpressionExecutor::GetCaseState(const CaseExpression &expr, DataChunk &input, idx_t count) -> CaseState & {
  auto [it, inserted] = case_states_.try_emplace(&expr);
  auto &state = it->second;
  if (inserted) {
    for (const auto &child : expr.children_) {
      CollectColumns(*child, state.columns_.emplace_back());
    }
    for (size_t i = 0; i < expr.WhenCount(); i++) {
      auto &conjuncts = state.conjuncts_.emplace_back();
      const bool in_place = CollectComparisonConjuncts(expr.When(i), conjuncts) &&
                            std::all_of(conjuncts.begin(), conjuncts.end(), [](const auto *cmp) {
                              return IsColumnOrConstant(*cmp->children_[0]) && IsColumnOrConstant(*cmp->children_[1]);
                            });
      if (!in_place) {
        conjuncts.clear();
      }
    }
    state.view_.InitializeEmpty(input.GetTypes());
  }
  if (state.capacity_ < count) {
    state.remaining_.Initialize(count);
    state.matched_.Initialize(count);
    state.view_matched_.Initialize(count);
    state.scratch_.Initialize(count);
    state.capacity_ = count;
  }
  return state;
}

auto ExpressionExecutor::EvaluateCase(const CaseExpression &expr, DataChunk &input, idx_t count) -> Vector {
  auto &state = GetCaseState(expr, input, count);
  const LogicalType type = expr.GetReturnType().GetType();
  std::optional<Vector> result;  // allocated by the first result that covers only some of the rows

  // Evaluate a THEN/ELSE over `rows` alone and put its values at those rows of the result.
  const auto emit = [&](const AbstractExpression &branch, const std::vector<idx_t> &columns,
                        const SelectionVector &rows, idx_t row_count) {
    if (!result.has_value()) {
      result.emplace(type);
    }
    FillView(state.view_, input, columns, rows, row_count);
    {
      Vector values = Evaluate(branch, state.view_, row_count);
      VectorOperations::Scatter(values, *result, rows, row_count);
    }
    ReleaseView(state.view_, columns);
  };

  // While no WHEN has matched, every row remains and `remaining_` is not filled in.
  idx_t remaining = count;
  for (size_t i = 0; i < expr.WhenCount() && remaining > 0; i++) {
    const bool all_remain = remaining == count;
    idx_t matched;
    if (!state.conjuncts_[i].empty()) {
      // Columns against constants: the comparison kernels take the rows to test, no view needed.
      matched = SelectConjuncts(state.conjuncts_[i], input, count, all_remain ? nullptr : &state.remaining_, remaining,
                                state.matched_, state.scratch_);
    } else if (all_remain) {
      matched = SelectRows(expr.When(i), input, count, state.matched_, state.scratch_);
    } else {
      // Other kernels run over every row they are given, and may fail on one an earlier WHEN took.
      const auto &columns = state.columns_[2 * i];
      FillView(state.view_, input, columns, state.remaining_, remaining);
      matched = SelectRows(expr.When(i), state.view_, remaining, state.view_matched_, state.scratch_);
      ReleaseView(state.view_, columns);
      for (idx_t k = 0; k < matched; k++) {
        state.matched_.SetIndex(k, state.remaining_.GetIndex(state.view_matched_.GetIndex(k)));
      }
    }
    if (matched == 0) {
      continue;
    }
    if (matched == count) {
      return Evaluate(expr.Then(i), input, count);
    }
    emit(expr.Then(i), state.columns_[2 * i + 1], state.matched_, matched);

    // remaining -= matched. Both are ascending and matched is a subset, so one merge pass does it, in
    // place: the write position never overtakes the read position.
    idx_t left = 0;
    idx_t next_matched = 0;
    for (idx_t k = 0; k < remaining; k++) {
      const idx_t row = all_remain ? k : state.remaining_.GetIndex(k);
      if (next_matched < matched && state.matched_.GetIndex(next_matched) == row) {
        next_matched++;
      } else {
        state.remaining_.SetIndex(left++, row);
      }
    }
    BUMBLEBEE_ASSERT(next_matched == matched, "a WHEN must report its rows in ascending order");
    remaining = left;
  }

  if (!result.has_value()) {
    return Evaluate(expr.Else(), input, count);
  }
  if (remaining > 0) {
    emit(expr.Else(), state.columns_.back(), state.remaining_, remaining);
  }
  return std::move(*result);
}

auto ExpressionExecutor::GetInList(const AbstractExpression &expr) -> const InList & {
  auto [it, inserted] = in_lists_.try_emplace(&expr);
  auto &prepared = it->second;
  if (!inserted) {
    return prepared;
  }

  const auto &children = expr.children_;
  auto &common = prepared.common_;
  common = children[0]->GetReturnType().GetType();
  prepared.constants_ = true;
  bool any_ubigint = common.GetTypeId() == LogicalTypeId::UBIGINT;
  for (size_t i = 1; i < children.size(); i++) {
    const auto type = children[i]->GetReturnType().GetType();
    common = LogicalType::CommonType(common, type);
    any_ubigint |= type.GetTypeId() == LogicalTypeId::UBIGINT;
    prepared.constants_ &= dynamic_cast<const ConstantValueExpression *>(children[i].get()) != nullptr;
  }
  const auto tested = children[0]->GetReturnType().GetType();
  const int tested_scale = tested.GetTypeId() == LogicalTypeId::DECIMAL ? tested.GetDecimalData().scale_ : 0;
  const bool finer = common.GetTypeId() == LogicalTypeId::DECIMAL && common.GetDecimalData().scale_ > tested_scale;
  if (any_ubigint && common.GetTypeId() == LogicalTypeId::DECIMAL) {
    // A DECIMAL is an int64: several UBIGINTs become the largest one, and may only be compared with a true DECIMAL.
    return prepared;  // compared one by one, see `Evaluate`
  }
  if (finer && prepared.constants_) {
    // Search at the scale of the tested value, which holds all of its values. A constant with more digits after the
    // point equals none of them.
    const bool numbers = std::all_of(children.begin(), children.end(), [](const auto &child) {
      const auto type = child->GetReturnType().GetType();
      return type.IsNumeric() || type.GetTypeId() == LogicalTypeId::UNKNOWN;
    });
    if (!numbers || tested.GetTypeId() == LogicalTypeId::UNKNOWN) {
      return prepared;
    }
    common = LogicalType::Decimal(LogicalType::MAX_DECIMAL_WIDTH_INT64, tested_scale);
  }
  const auto ptype = common.GetPhysicalType();
  const bool strings = ptype == PhysicalType::STRING;
  if (!prepared.constants_ || (!strings && !IsBinarySearchable(ptype))) {
    return prepared;  // searchable_ stays false: the general kernel handles it
  }
  const idx_t width = LogicalType::SizeOf(ptype);
  if (!strings) {
    prepared.sorted_.resize((children.size() - 1) * width);
  }
  idx_t n = 0;
  for (size_t i = 1; i < children.size(); i++) {
    const auto &value = static_cast<const ConstantValueExpression &>(*children[i]).val_;
    if (value.IsNull()) {
      prepared.has_null_ = true;
      continue;  // a NULL never matches; it only makes a non-match unknown
    }
    // Cast through a one-row vector so the element lands in exactly the representation the general
    // kernel's Equals would have compared against.
    Vector one(value);
    const auto type = value.GetType();
    const int scale = type.GetTypeId() == LogicalTypeId::DECIMAL ? type.GetDecimalData().scale_ : 0;
    if (finer && scale > tested_scale) {
      Vector digits = CastForComparison(std::move(one), LogicalType::Decimal(common.GetDecimalData().width_, scale), 1);
      digits.Normalify(1);
      const auto number = FlatVector::GetData<int64_t>(digits)[0];
      const auto factor = NumericHelper::POWERS_OF_TEN[scale - tested_scale];
      if (number % factor == 0) {
        const int64_t shortened = number / factor;
        std::memcpy(prepared.sorted_.data() + n * width, &shortened, width);
        n++;
      }
      continue;
    }
    Vector at_common = CastForComparison(std::move(one), common, 1);
    at_common.Normalify(1);
    if (strings) {
      const auto &str = FlatVector::GetData<string_t>(at_common)[0];
      prepared.strings_.emplace(str.GetDataUnsafe(), str.Size());
      continue;
    }
    std::memcpy(prepared.sorted_.data() + n * width, at_common.GetData(), width);
    n++;
  }
  prepared.sorted_.resize(n * width);
  prepared.count_ = n;
  prepared.searchable_ = true;
  if (strings) {
    return prepared;
  }

  switch (ptype) {
    case PhysicalType::TINYINT:
      SortRawValues<int8_t>(prepared.sorted_, n);
      break;
    case PhysicalType::SMALLINT:
      SortRawValues<int16_t>(prepared.sorted_, n);
      break;
    case PhysicalType::INTEGER:
      SortRawValues<int32_t>(prepared.sorted_, n);
      break;
    case PhysicalType::BIGINT:
      SortRawValues<int64_t>(prepared.sorted_, n);
      break;
    case PhysicalType::UTINYINT:
      SortRawValues<uint8_t>(prepared.sorted_, n);
      break;
    case PhysicalType::USMALLINT:
      SortRawValues<uint16_t>(prepared.sorted_, n);
      break;
    case PhysicalType::UINTEGER:
      SortRawValues<uint32_t>(prepared.sorted_, n);
      break;
    default:
      SortRawValues<uint64_t>(prepared.sorted_, n);
      break;
  }
  return prepared;
}

void ExpressionExecutor::ExecuteExpression(idx_t expr_idx, DataChunk &input, Vector &result) {
  Vector v = Evaluate(*roots_[expr_idx], input, input.GetSize());
  result.Reference(v);
}

void ExpressionExecutor::Execute(DataChunk &input, DataChunk &result) {
  const idx_t count = input.GetSize();
  for (idx_t i = 0; i < roots_.size(); i++) {
    Vector v = Evaluate(*roots_[i], input, count);
    result.data_[i].Reference(v);  // shares the data manager; v may safely go out of scope
  }
  result.SetCardinality(count);
}

auto ExpressionExecutor::Select(DataChunk &input, SelectionVector &sel) -> idx_t {
  const idx_t count = input.GetSize();
  if (narrow_scratch_size_ < count) {
    narrow_scratch_.Initialize(count);
    narrow_scratch_size_ = count;
  }
  return SelectRows(*roots_[0], input, count, sel, narrow_scratch_);
}

auto ExpressionExecutor::SelectConjuncts(const std::vector<const ComparisonExpression *> &conjuncts, DataChunk &input,
                                         idx_t count, const SelectionVector *rows, idx_t row_count,
                                         SelectionVector &sel, SelectionVector &scratch) -> idx_t {
  // Ping-pong so the final comparison lands in the caller's `sel`.
  SelectionVector *next = (conjuncts.size() % 2 == 1) ? &sel : &scratch;
  const SelectionVector *cur = rows;
  idx_t n = row_count;
  for (const auto *cmp : conjuncts) {
    if (n == 0) {
      return 0;
    }
    Vector left0 = Evaluate(*cmp->children_[0], input, count);
    Vector right0 = Evaluate(*cmp->children_[1], input, count);
    const LogicalType common = LogicalType::CommonType(left0.GetLogicalType(), right0.GetLogicalType());
    if (common.GetTypeId() == LogicalTypeId::UNKNOWN) {
      return 0;  // two untyped NULLs: never true
    }
    Vector left = CastForComparison(std::move(left0), common, count);
    Vector right = CastForComparison(std::move(right0), common, count);
    n = RunCompare(cmp->comp_type_, left, right, cur, n, next);
    cur = next;
    next = (next == &sel) ? &scratch : &sel;
  }
  BUMBLEBEE_ASSERT(cur == &sel, "the narrowing chain must end in the caller's selection");
  return n;
}

auto ExpressionExecutor::SelectRows(const AbstractExpression &expr, DataChunk &input, idx_t count, SelectionVector &sel,
                                    SelectionVector &scratch) -> idx_t {
  // Conjunctions of comparisons (including the bare single comparison — the overwhelmingly
  // common filter shape) run as a narrowing chain: each comparison kernel writes original row
  // indexes and the next one tests only those. The general path below would instead materialize
  // a boolean vector per node, AND them element-wise over EVERY row, and rescan the result per
  // row — a date-range `a >= x AND a < y` over a full scan pays that on all 100M rows.
  std::vector<const ComparisonExpression *> conjuncts;
  if (count > 0 && CollectComparisonConjuncts(expr, conjuncts) &&
      std::none_of(conjuncts.begin(), conjuncts.end(),
                   [&](const auto *cmp) { return conjuncts.size() > 1 && CanFail(*cmp); })) {
    return SelectConjuncts(conjuncts, input, count, nullptr, count, sel, scratch);
  }
  return count > 0 ? SelectNarrowed(expr, input, count, nullptr, count, sel) : 0;
}

ExpressionExecutor::BorrowedSelection::BorrowedSelection(ExpressionExecutor &owner, idx_t count) : owner_(owner) {
  if (owner.spare_selections_.empty()) {
    sel_ = std::make_unique<Sized>();
  } else {
    sel_ = std::move(owner.spare_selections_.back());
    owner.spare_selections_.pop_back();
  }
  if (sel_->size_ < count) {
    sel_->sel_.Initialize(count);
    sel_->size_ = count;
  }
}

/** @brief Copy a selection's rows, or 0..count-1 for nullptr. */
static void CopyRows(const SelectionVector *rows, idx_t count, SelectionVector &out) {
  for (idx_t i = 0; i < count; i++) {
    out.SetIndex(i, rows != nullptr ? rows->GetIndex(i) : i);
  }
}

/** @brief Drop `matched`, a subset, from `rows` in place; both ascending. */
static auto RemoveRows(SelectionVector &rows, idx_t row_count, const SelectionVector &matched, idx_t matched_count)
    -> idx_t {
  idx_t left = 0;
  idx_t next = 0;
  for (idx_t i = 0; i < row_count; i++) {
    const idx_t row = rows.GetIndex(i);
    if (next < matched_count && matched.GetIndex(next) == row) {
      next++;
    } else {
      rows.SetIndex(left++, row);
    }
  }
  return left;
}

/** @brief Write to `sel` the rows of `rows` (nullptr = all) that are not in `rest`, a subset; all ascending. */
static auto SubtractRows(const SelectionVector *rows, idx_t row_count, const SelectionVector &rest, idx_t rest_count,
                         SelectionVector &sel) -> idx_t {
  idx_t n = 0;
  idx_t next = 0;
  for (idx_t i = 0; i < row_count; i++) {
    const idx_t row = rows != nullptr ? rows->GetIndex(i) : i;
    if (next < rest_count && rest.GetIndex(next) == row) {
      next++;
    } else {
      sel.SetIndex(n++, row);
    }
  }
  return n;
}

auto ExpressionExecutor::SelectNarrowed(const AbstractExpression &expr, DataChunk &input, idx_t count,
                                        const SelectionVector *rows, idx_t row_count, SelectionVector &sel) -> idx_t {
  // Comparisons first: they are the common case, and a failed dynamic_cast ahead of them shows up in profiles.
  if (const auto *cmp = dynamic_cast<const ComparisonExpression *>(&expr); cmp != nullptr) {
    if (rows != nullptr && CanFail(expr)) {
      return SelectEvaluated(expr, input, count, rows, row_count, sel);
    }
    return SelectConjuncts({cmp}, input, count, rows, row_count, sel, sel);  // one comparison: no scratch
  }

  if (const auto *logic = dynamic_cast<const LogicExpression *>(&expr); logic != nullptr) {
    BorrowedSelection other(*this, count);
    // The side that can fail goes last, wherever the query has it: the other one may be its guard.
    const bool swap = CanFail(*logic->children_[0]) && !CanFail(*logic->children_[1]);
    const auto &first = *logic->children_[swap ? 1 : 0];
    const auto &second = *logic->children_[swap ? 0 : 1];
    if (logic->logic_type_ == LogicType::And) {
      const idx_t n = SelectNarrowed(first, input, count, rows, row_count, *other);
      return n == 0 ? 0 : SelectNarrowed(second, input, count, &*other, n, sel);
    }
    // OR: what the left side matched is settled, the right side sees the others.
    BorrowedSelection rest(*this, count);
    const idx_t left = SelectNarrowed(first, input, count, rows, row_count, *other);
    CopyRows(rows, row_count, *rest);
    idx_t n_rest = RemoveRows(*rest, row_count, *other, left);
    if (n_rest > 0) {
      const idx_t right = SelectNarrowed(second, input, count, &*rest, n_rest, *other);
      n_rest = RemoveRows(*rest, n_rest, *other, right);
    }
    return SubtractRows(rows, row_count, *rest, n_rest, sel);
  }

  if (rows != nullptr && CanFail(expr)) {
    return SelectEvaluated(expr, input, count, rows, row_count, sel);
  }

  if (const auto *in = dynamic_cast<const InExpression *>(&expr); in != nullptr && !in->negated_) {
    // Only a short list of strings is compared item by item, each on the rows no earlier one matched:
    // Evaluate looks the others up. An element to compute may fail on a row an earlier one matched.
    const auto &prepared = GetInList(*in);
    const auto &common = prepared.common_;
    if (prepared.constants_ && common.GetPhysicalType() == PhysicalType::STRING &&
        in->children_.size() - 1 <= MAX_COMPARED_STRINGS) {
      // Without a NOT, a row is selected iff it equals an item: a NULL makes no difference.
      Vector tested = CastForComparison(Evaluate(*in->children_[0], input, count), common, count);
      BorrowedSelection rest(*this, count);
      BorrowedSelection matched(*this, count);
      CopyRows(rows, row_count, *rest);
      idx_t n_rest = row_count;
      for (size_t i = 1; i < in->children_.size() && n_rest > 0; i++) {
        Vector item = CastForComparison(Evaluate(*in->children_[i], input, count), common, count);
        const idx_t n = VectorOperations::Equals(tested, item, &*rest, n_rest, &*matched);
        n_rest = RemoveRows(*rest, n_rest, *matched, n);
      }
      return SubtractRows(rows, row_count, *rest, n_rest, sel);
    }
  }

  return SelectEvaluated(expr, input, count, rows, row_count, sel);
}

auto ExpressionExecutor::SelectEvaluated(const AbstractExpression &expr, DataChunk &input, idx_t count,
                                         const SelectionVector *rows, idx_t row_count, SelectionVector &sel) -> idx_t {
  // Over a view of the rows to test, unless that is most of them: reading through a selection costs too.
  const bool use_view = rows != nullptr && (row_count < count / 2 || CanFail(expr));
  ViewState *state = nullptr;
  if (use_view) {
    auto [it, inserted] = view_states_.try_emplace(&expr);
    state = &it->second;
    if (inserted) {
      CollectColumns(expr, state->columns_);
      state->view_.InitializeEmpty(input.GetTypes());
    }
    FillView(state->view_, input, state->columns_, *rows, row_count);
  }
  idx_t n = 0;
  {
    const idx_t evaluated = use_view ? row_count : count;
    Vector b = Evaluate(expr, use_view ? state->view_ : input, evaluated);
    b.Normalify(evaluated);
    const auto *data = FlatVector::GetData<uint8_t>(b);
    const auto &validity = b.Validity();
    const bool all_valid = validity.AllValid();
    for (idx_t i = 0; i < row_count; i++) {
      const idx_t row = rows != nullptr ? rows->GetIndex(i) : i;
      const idx_t at = use_view ? i : row;
      if (data[at] != 0 && (all_valid || validity.RowIsValid(at))) {
        sel.SetIndex(n++, row);
      }
    }
  }
  if (use_view) {
    ReleaseView(state->view_, state->columns_);
  }
  return n;
}

}  // namespace bumblebee
