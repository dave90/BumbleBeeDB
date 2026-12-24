//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// literal_insert_test.cpp
//
// Identification: test/unit/execution/operator/persistent/literal_insert_test.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/operator/persistent/literal_insert.h"

#include <memory>
#include <string>
#include <vector>

#include "binder/statement/insert_statement.h"
#include "common/config.h"
#include "common/exception.h"
#include "fmt/format.h"
#include "frontend_test_util.h"
#include "gtest/gtest.h"
#include "main/connection.h"
#include "main/database_instance.h"

namespace bumblebee {
namespace {

/** @brief Whether `sql`, an INSERT into the test catalog, can be written without a plan. */
auto IsLiteralInsert(const Catalog &catalog, const std::string &sql) -> bool {
  auto statements = TryBind(catalog, sql);
  EXPECT_EQ(statements.size(), 1U);
  return LiteralInsert::TryCreate(dynamic_cast<const InsertStatement &>(*statements[0])).has_value();
}

auto ScalarInt(Connection &connection, const std::string &sql) -> int64_t {
  const auto rows = connection.ExecuteSqlStatement(sql).MaterializeRows();
  EXPECT_EQ(rows.size(), 1U);
  return rows.front().front().GetAs<int64_t>();
}

}  // namespace

TEST(LiteralInsertTest, RecognizesLiteralRowsOnly) {
  auto catalog = MakeTestCatalog();
  EXPECT_TRUE(IsLiteralInsert(*catalog, "INSERT INTO a VALUES (1, 2)"));
  EXPECT_TRUE(IsLiteralInsert(*catalog, "INSERT INTO a VALUES (1, NULL), (NULL, -2)"));
  // One cell to compute is enough to need a plan.
  EXPECT_FALSE(IsLiteralInsert(*catalog, "INSERT INTO a VALUES (1, 2), (3, 2 + 2)"));
  EXPECT_FALSE(IsLiteralInsert(*catalog, "INSERT INTO a SELECT * FROM b"));
  EXPECT_FALSE(IsLiteralInsert(*catalog, "INSERT INTO a SELECT * FROM (VALUES (1, 2)) v(p, q)"));
}

TEST(LiteralInsertTest, RefusesValuesThatDoNotFit) {
  auto catalog = MakeTestCatalog();
  EXPECT_THROW(IsLiteralInsert(*catalog, "INSERT INTO a VALUES (1)"), PlannerException);
  EXPECT_THROW(IsLiteralInsert(*catalog, "INSERT INTO a VALUES (1, 'x')"), PlannerException);
}

TEST(LiteralInsertTest, WritesSeveralChunksAndCastsEachColumn) {
  auto connection = DatabaseInstance::CreateConnection(std::make_shared<DatabaseInstance>());
  connection->ExecuteSqlStatement("CREATE TABLE t(k BIGINT, x DOUBLE, s VARCHAR)");

  // Column x mixes integers and doubles, so its common type is not the type of every cell.
  const idx_t rows = 2 * STANDARD_VECTOR_SIZE + 7;
  std::string sql = "INSERT INTO t VALUES ";
  for (idx_t i = 0; i < rows; i++) {
    sql += fmt::format("{}({}, {}, {})", i == 0 ? "" : ",", i, i % 2 == 0 ? "1" : "0.5",
                       i % 3 == 0 ? "NULL" : fmt::format("'a value of row {}'", i));
  }
  EXPECT_EQ(ScalarInt(*connection, sql), static_cast<int64_t>(rows));

  const auto count = static_cast<int64_t>(rows);
  EXPECT_EQ(ScalarInt(*connection, "SELECT count(*) FROM t WHERE _id = k"), count);
  EXPECT_EQ(ScalarInt(*connection, "SELECT count(*) FROM t WHERE x = 1"), (count + 1) / 2);
  EXPECT_EQ(ScalarInt(*connection, "SELECT count(*) FROM t WHERE x = 0.5"), count / 2);
  EXPECT_EQ(ScalarInt(*connection, "SELECT count(*) FROM t WHERE s IS NULL"), (count + 2) / 3);
}

TEST(LiteralInsertTest, FailedInsertAbortsTheTransaction) {
  auto connection = DatabaseInstance::CreateConnection(std::make_shared<DatabaseInstance>());
  connection->ExecuteSqlStatement("CREATE TABLE t(k INT PRIMARY KEY, d DATE)");
  connection->ExecuteSqlStatement("INSERT INTO t VALUES (1, '2024-01-01')");

  connection->BeginTransaction();
  connection->ExecuteSqlStatement("INSERT INTO t VALUES (2, NULL)");
  EXPECT_THROW(connection->ExecuteSqlStatement("INSERT INTO t VALUES (3, 'no date')"), ExecutionException);
  EXPECT_EQ(ScalarInt(*connection, "SELECT count(*) FROM t"), 1);

  EXPECT_THROW(connection->ExecuteSqlStatement("INSERT INTO t VALUES (4, NULL), (1, NULL)"), ConflictException);
  EXPECT_EQ(ScalarInt(*connection, "SELECT count(*) FROM t"), 1);
}

}  // namespace bumblebee
