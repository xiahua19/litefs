// Tests for the transactional key/value store: snapshot isolation, conflict
// detection, group commit, recovery and checkpointing.

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "litefs/kv/mvcc_store.h"
#include "test_framework.h"

namespace {

using litefs::ErrorCode;
using litefs::Status;
using litefs::kv::MvccStore;
using litefs::kv::MvccStoreOptions;
using litefs::kv::Transaction;
using litefs::testing::TempDir;

std::unique_ptr<MvccStore> openStore(const TempDir& directory, bool sync_on_commit = false) {
  MvccStoreOptions options;
  options.directory = directory.sub("meta");
  options.sync_on_commit = sync_on_commit;
  auto store = std::make_unique<MvccStore>(options);
  const Status status = store->open();
  if (!status.ok()) {
    litefs::testing::reportFailure(__FILE__, __LINE__,
                                   "cannot open the store: " + status.toString());
    return nullptr;
  }
  return store;
}

}  // namespace

LITEFS_TEST(kv_put_get_and_delete) {
  TempDir directory;
  auto store = openStore(directory);
  REQUIRE(store != nullptr);

  {
    auto txn = store->begin();
    REQUIRE_OK(txn.status());
    REQUIRE_OK(txn.value()->put("alpha", "one"));
    REQUIRE_OK(txn.value()->put("beta", "two"));
    REQUIRE_OK(txn.value()->commit());
  }
  {
    auto txn = store->begin();
    REQUIRE_OK(txn.status());
    auto alpha = txn.value()->get("alpha");
    REQUIRE(alpha.ok());
    REQUIRE(alpha.value().has_value());
    CHECK(*alpha.value() == "one");

    auto missing = txn.value()->get("missing");
    REQUIRE(missing.ok());
    CHECK(!missing.value().has_value());

    REQUIRE_OK(txn.value()->del("alpha"));
    REQUIRE_OK(txn.value()->commit());
  }
  {
    auto txn = store->begin();
    REQUIRE_OK(txn.status());
    auto alpha = txn.value()->get("alpha");
    REQUIRE(alpha.ok());
    CHECK(!alpha.value().has_value());
    auto beta = txn.value()->get("beta");
    REQUIRE(beta.ok());
    CHECK(beta.value().has_value());
  }
}

LITEFS_TEST(kv_reads_your_own_writes) {
  TempDir directory;
  auto store = openStore(directory);
  REQUIRE(store != nullptr);

  auto txn = store->begin();
  REQUIRE_OK(txn.status());
  REQUIRE_OK(txn.value()->put("key", "first"));
  auto value = txn.value()->get("key");
  REQUIRE(value.ok());
  REQUIRE(value.value().has_value());
  CHECK(*value.value() == "first");

  REQUIRE_OK(txn.value()->put("key", "second"));
  value = txn.value()->get("key");
  REQUIRE(value.ok());
  REQUIRE(value.value().has_value());
  CHECK(*value.value() == "second");

  REQUIRE_OK(txn.value()->del("key"));
  value = txn.value()->get("key");
  REQUIRE(value.ok());
  CHECK(!value.value().has_value());
}

LITEFS_TEST(kv_snapshot_isolation_and_conflict) {
  TempDir directory;
  auto store = openStore(directory);
  REQUIRE(store != nullptr);

  auto reader = store->begin();
  REQUIRE_OK(reader.status());
  auto before = reader.value()->get("key");
  REQUIRE(before.ok());
  CHECK(!before.value().has_value());

  {
    auto writer = store->begin();
    REQUIRE_OK(writer.status());
    REQUIRE_OK(writer.value()->put("key", "written"));
    REQUIRE_OK(writer.value()->commit());
  }

  // The open transaction keeps reading from its own snapshot.
  auto after = reader.value()->get("key");
  REQUIRE(after.ok());
  CHECK(!after.value().has_value());

  auto snapshot = reader.value()->snapshotGet("key");
  REQUIRE(snapshot.ok());
  CHECK(!snapshot.value().has_value());

  // ... and committing it now conflicts with the newer version.
  REQUIRE_OK(reader.value()->put("other", "value"));
  const Status committed = reader.value()->commit();
  CHECK(committed.code() == ErrorCode::kConflict);
  CHECK(store->stats().conflicts == 1);
}

LITEFS_TEST(kv_range_scan_is_ordered_and_hides_tombstones) {
  TempDir directory;
  auto store = openStore(directory);
  REQUIRE(store != nullptr);

  {
    auto txn = store->begin();
    REQUIRE_OK(txn.status());
    for (const char* key : {"a", "b", "c", "d", "e"}) {
      REQUIRE_OK(txn.value()->put(key, key));
    }
    REQUIRE_OK(txn.value()->commit());
  }
  {
    auto txn = store->begin();
    REQUIRE_OK(txn.status());
    REQUIRE_OK(txn.value()->del("c"));
    REQUIRE_OK(txn.value()->commit());
  }

  auto txn = store->begin();
  REQUIRE_OK(txn.status());
  auto entries = txn.value()->scan("a", "z", 0, false);
  REQUIRE(entries.ok());
  REQUIRE(entries.value().size() == 4);
  CHECK(entries.value()[0].key == "a");
  CHECK(entries.value()[1].key == "b");
  CHECK(entries.value()[2].key == "d");
  CHECK(entries.value()[3].key == "e");

  auto limited = txn.value()->scan("a", "z", 2, true);
  REQUIRE(limited.ok());
  CHECK(limited.value().size() == 2);
}

LITEFS_TEST(kv_scan_conflict_is_detected) {
  TempDir directory;
  auto store = openStore(directory);
  REQUIRE(store != nullptr);

  {
    auto txn = store->begin();
    REQUIRE_OK(txn.status());
    REQUIRE_OK(txn.value()->put("a", "1"));
    REQUIRE_OK(txn.value()->commit());
  }

  auto scanner = store->begin();
  REQUIRE_OK(scanner.status());
  auto entries = scanner.value()->scan("a", "z", 0, false);
  REQUIRE(entries.ok());

  {
    auto writer = store->begin();
    REQUIRE_OK(writer.status());
    REQUIRE_OK(writer.value()->put("b", "2"));
    REQUIRE_OK(writer.value()->commit());
  }

  REQUIRE_OK(scanner.value()->put("z", "3"));
  CHECK(scanner.value()->commit().code() == ErrorCode::kConflict);
}

LITEFS_TEST(kv_recovers_from_the_log) {
  TempDir directory;
  {
    auto store = openStore(directory);
    REQUIRE(store != nullptr);
    for (int i = 0; i < 32; ++i) {
      auto txn = store->begin();
      REQUIRE_OK(txn.status());
      REQUIRE_OK(txn.value()->put("key-" + std::to_string(i), std::to_string(i)));
      REQUIRE_OK(txn.value()->commit());
    }
  }
  auto store = openStore(directory);
  REQUIRE(store != nullptr);
  auto txn = store->begin();
  REQUIRE_OK(txn.status());
  for (int i = 0; i < 32; ++i) {
    auto value = txn.value()->get("key-" + std::to_string(i));
    REQUIRE(value.ok());
    REQUIRE(value.value().has_value());
    CHECK(*value.value() == std::to_string(i));
  }
  CHECK(store->lastVersion() >= 32);
}

LITEFS_TEST(kv_checkpoint_then_recover) {
  TempDir directory;
  {
    auto store = openStore(directory);
    REQUIRE(store != nullptr);
    auto txn = store->begin();
    REQUIRE_OK(txn.status());
    REQUIRE_OK(txn.value()->put("before", "checkpoint"));
    REQUIRE_OK(txn.value()->commit());

    REQUIRE_OK(store->checkpoint());
    CHECK(store->stats().checkpoints == 1);

    txn = store->begin();
    REQUIRE_OK(txn.status());
    REQUIRE_OK(txn.value()->put("after", "checkpoint"));
    REQUIRE_OK(txn.value()->commit());
  }
  auto store = openStore(directory);
  REQUIRE(store != nullptr);
  auto txn = store->begin();
  REQUIRE_OK(txn.status());
  auto before = txn.value()->get("before");
  REQUIRE(before.ok());
  REQUIRE(before.value().has_value());
  CHECK(*before.value() == "checkpoint");
  auto after = txn.value()->get("after");
  REQUIRE(after.ok());
  REQUIRE(after.value().has_value());
  CHECK(*after.value() == "checkpoint");
}

LITEFS_TEST(kv_ignores_a_torn_tail_record) {
  TempDir directory;
  {
    auto store = openStore(directory);
    REQUIRE(store != nullptr);
    auto txn = store->begin();
    REQUIRE_OK(txn.status());
    REQUIRE_OK(txn.value()->put("key", "value"));
    REQUIRE_OK(txn.value()->commit());
  }

  // Simulate a crash in the middle of an append.
  const std::string log = directory.sub("meta") + "/wal.log";
  std::FILE* file = std::fopen(log.c_str(), "ab");
  REQUIRE(file != nullptr);
  const char garbage[] = "\x01\x02\x03\x04\x05";
  std::fwrite(garbage, 1, sizeof(garbage), file);
  std::fclose(file);

  auto store = openStore(directory);
  REQUIRE(store != nullptr);
  auto txn = store->begin();
  REQUIRE_OK(txn.status());
  auto value = txn.value()->get("key");
  REQUIRE(value.ok());
  REQUIRE(value.value().has_value());
  CHECK(*value.value() == "value");
}

LITEFS_TEST(kv_group_commit_under_concurrency) {
  TempDir directory;
  auto store = openStore(directory);
  REQUIRE(store != nullptr);

  constexpr int kThreads = 8;
  constexpr int kPerThread = 64;
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&store, &failures, t] {
      for (int i = 0; i < kPerThread; ++i) {
        auto txn = store->begin();
        if (!txn.ok()) {
          failures.fetch_add(1);
          return;
        }
        const std::string key = "t" + std::to_string(t) + "-" + std::to_string(i);
        if (!txn.value()->put(key, key).ok() || !txn.value()->commit().ok()) {
          failures.fetch_add(1);
        }
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  CHECK(failures.load() == 0);
  CHECK(store->stats().live_keys >= static_cast<uint64_t>(kThreads * kPerThread));
  CHECK(store->stats().commits >= static_cast<uint64_t>(kThreads * kPerThread));
}

LITEFS_TEST(kv_optimistic_counter_with_retries) {
  TempDir directory;
  auto store = openStore(directory);
  REQUIRE(store != nullptr);

  {
    auto txn = store->begin();
    REQUIRE_OK(txn.status());
    REQUIRE_OK(txn.value()->put("counter", "0"));
    REQUIRE_OK(txn.value()->commit());
  }

  constexpr int kThreads = 4;
  constexpr int kIncrements = 25;
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&store] {
      for (int i = 0; i < kIncrements; ++i) {
        for (;;) {
          auto txn = store->begin();
          if (!txn.ok()) {
            return;
          }
          auto current = txn.value()->get("counter");
          if (!current.ok() || !current.value().has_value()) {
            return;
          }
          const long value = std::stol(*current.value()) + 1;
          if (!txn.value()->put("counter", std::to_string(value)).ok()) {
            return;
          }
          const Status status = txn.value()->commit();
          if (status.ok()) {
            break;
          }
          if (status.code() != ErrorCode::kConflict) {
            return;
          }
          txn.value()->reset();
        }
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }

  auto txn = store->begin();
  REQUIRE_OK(txn.status());
  auto value = txn.value()->get("counter");
  REQUIRE(value.ok());
  REQUIRE(value.value().has_value());
  CHECK(*value.value() == std::to_string(kThreads * kIncrements));
}

LITEFS_TEST(kv_read_only_transactions_never_conflict) {
  TempDir directory;
  auto store = openStore(directory);
  REQUIRE(store != nullptr);

  {
    auto txn = store->begin();
    REQUIRE_OK(txn.status());
    REQUIRE_OK(txn.value()->put("key", "one"));
    REQUIRE_OK(txn.value()->commit());
  }

  auto reader = store->begin(/*read_only=*/true);
  REQUIRE_OK(reader.status());
  auto value = reader.value()->get("key");
  REQUIRE(value.ok());

  {
    auto writer = store->begin();
    REQUIRE_OK(writer.status());
    REQUIRE_OK(writer.value()->put("key", "two"));
    REQUIRE_OK(writer.value()->commit());
  }

  CHECK(reader.value()->commit().ok());
  CHECK(reader.value()->put("key", "three").code() == ErrorCode::kInvalidArgument);
}
