//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// late_materialization_test.cpp
//
// Identification: test/unit/optimizer/late_materialization_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

#include "bumblebee_instance.h"
#include "gtest/gtest.h"

namespace bumblebee {

/** An instance with an external table `t` in its own folder. */
class LateMaterializationTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / ("bumblebee_late_mat_" + std::to_string(::getpid()) + "_" +
                                                     ::testing::UnitTest::GetInstance()->current_test_info()->name());
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    Run("CREATE TABLE t (k BIGINT, a INT, b VARCHAR, c INT, d INT) WITH (format='parquet', location='" + dir_.string() +
        "');");
  }
  void TearDown() override { std::filesystem::remove_all(dir_); }

  static auto RunOn(Connection &connection, const std::string &sql) -> std::string {
    std::stringstream ss;
    SimpleStreamWriter writer(ss, /*disable_header=*/true);
    connection.ExecuteSql(sql, writer);
    return ss.str();
  }
  auto Run(const std::string &sql) -> std::string { return RunOn(*connection_, sql); }
  auto Rewritten(const std::string &sql) -> bool {
    return Run("EXPLAIN (physical) " + sql).find("ParquetRowFetch") != std::string::npos;
  }
  /** @brief Append one part file with keys [from, from + n), every other column derived from the key. */
  void InsertRange(int from, int n) {
    std::string values;
    for (int k = from; k < from + n; k++) {
      const auto ks = std::to_string(k);
      values += (values.empty() ? "(" : ",(") + ks + "," + ks + ",'row number " + ks + "'," + ks + "," + ks + ")";
    }
    Run("INSERT INTO t VALUES " + values + ";");
  }

  BumbleBeeInstance instance_;
  std::shared_ptr<Connection> connection_ = instance_.Connect();
  std::filesystem::path dir_;
};

TEST_F(LateMaterializationTest, AppliesToSmallWideTopNOnly) {
  InsertRange(0, 10);
  EXPECT_TRUE(Rewritten("SELECT * FROM t ORDER BY k LIMIT 10;"));
  EXPECT_TRUE(Rewritten("SELECT * FROM t WHERE b LIKE '%7%' ORDER BY k DESC LIMIT 1;"));
  EXPECT_TRUE(Rewritten("SELECT b, k, c, d FROM t ORDER BY k LIMIT 3;"));

  EXPECT_FALSE(Rewritten("SELECT * FROM t ORDER BY k LIMIT 51;")) << "too many rows to fetch one by one";
  EXPECT_FALSE(Rewritten("SELECT * FROM t LIMIT 10;")) << "no TopN";
  EXPECT_FALSE(Rewritten("SELECT k, a FROM t ORDER BY k, a LIMIT 3;")) << "nothing left to fetch";
  Run("CREATE TABLE h (k BIGINT, a INT, b INT, c INT);");
  EXPECT_FALSE(Rewritten("SELECT * FROM h ORDER BY k LIMIT 3;")) << "heap tables have no row ids in SQL plans";
}

// Rows past the first chunk of a row group, in several files: positions must resolve exactly.
TEST_F(LateMaterializationTest, FetchesTheRightRowsAcrossChunksAndFiles) {
  for (int f = 0; f < 3; f++) {
    InsertRange(f * 10000, 5000);
  }
  for (const int k : {0, 1023, 1024, 4999, 10000, 12500, 24999}) {
    const auto ks = std::to_string(k);
    EXPECT_EQ(Run("SELECT * FROM t WHERE k >= " + ks + " ORDER BY k LIMIT 1;"),
              ks + "\t" + ks + "\t'row number " + ks + "'\t" + ks + "\t" + ks + "\t\n");
  }
  // The kept rows straddle a file boundary.
  const auto out = Run("SELECT * FROM t WHERE k > 4997 ORDER BY k LIMIT 4;");
  EXPECT_LT(out.find("row number 4999"), out.find("row number 10000"));
  EXPECT_NE(out.find("row number 10001"), std::string::npos);
}

// The OFFSET belongs to the first phase alone: applying it again over the fetched rows would lose them.
TEST_F(LateMaterializationTest, OffsetIsAppliedOnce) {
  InsertRange(0, 3000);
  const std::string sql = "SELECT * FROM t ORDER BY k LIMIT 2 OFFSET 1500;";
  EXPECT_TRUE(Rewritten(sql));
  EXPECT_EQ(Run(sql), "1500\t1500\t'row number 1500'\t1500\t1500\t\n1501\t1501\t'row number 1501'\t1501\t1501\t\n");
}

// The two phases must see one file list although a writer keeps rewriting files (shifting row ids).
// Every row read must be internally consistent, whichever version of the table it came from.
TEST_F(LateMaterializationTest, ConcurrentRewritesNeverMixRows) {
  for (int f = 0; f < 4; f++) {
    InsertRange(f * 100, 50);
  }
  std::atomic<bool> done{false};
  std::thread writer([&]() {
    auto connection = instance_.Connect();
    for (int i = 0; i < 20; i++) {
      RunOn(*connection, "DELETE FROM t WHERE k = " + std::to_string(i) + ";");
    }
    done = true;
  });
  int reads = 0;
  while (!done || reads < 5) {
    std::istringstream rows(Run("SELECT * FROM t WHERE c >= 0 ORDER BY k LIMIT 10;"));
    std::string line;
    int count = 0;
    while (std::getline(rows, line)) {
      const auto k = line.substr(0, line.find('\t'));
      EXPECT_EQ(line, k + "\t" + k + "\t'row number " + k + "'\t" + k + "\t" + k + "\t");
      count++;
    }
    EXPECT_EQ(count, 10);
    reads++;
  }
  writer.join();
}

}  // namespace bumblebee
