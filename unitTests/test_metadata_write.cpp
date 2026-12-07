#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <exiv2/exiv2.hpp>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {
namespace fs = std::filesystem;

bool hasValue(const std::vector<Exiv2::MetadataValueVersion>& values, const std::string& value) {
  for (const auto& item : values) {
    if (item.value == value) {
      return true;
    }
  }
  return false;
}

std::string uniquePath(const std::string& suffix) {
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  return (fs::temp_directory_path() / ("exiv2-metadata-write-" + std::to_string(stamp) + suffix)).string();
}
}  // namespace

TEST(MetadataWriteCoordinator, SameFieldConcurrentWritesRetainEveryValue) {
  Exiv2::MetadataWriteCoordinator coordinator;
  constexpr int writerCount = 16;
  const std::string file = "/batch/import/same-field.jpg";
  const std::string field = "Exif.Photo.UserComment";
  std::atomic<bool> go{false};
  std::vector<Exiv2::MetadataWriteResult> results(writerCount);
  std::vector<std::thread> threads;
  threads.reserve(writerCount);

  for (int i = 0; i < writerCount; ++i) {
    threads.emplace_back([&, i] {
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      Exiv2::MetadataWriteRequest request;
      request.file = file;
      request.field = field;
      request.writer = "writer-" + std::to_string(i);
      request.value = "value-" + std::to_string(i);
      results[i] = coordinator.write(request);
    });
  }

  go.store(true, std::memory_order_release);
  for (auto& thread : threads) {
    thread.join();
  }

  int written = 0;
  int conflicts = 0;
  for (const auto& result : results) {
    EXPECT_TRUE(result.success());
    EXPECT_FALSE(result.externalModification);
    if (result.status == Exiv2::MetadataWriteStatus::written) {
      ++written;
    } else if (result.status == Exiv2::MetadataWriteStatus::conflict) {
      ++conflicts;
    }
  }

  EXPECT_EQ(written, 1);
  EXPECT_EQ(conflicts, writerCount - 1);

  const auto rows = coordinator.table();
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(rows[0].file, file);
  EXPECT_EQ(rows[0].field, field);
  EXPECT_EQ(rows[0].version, static_cast<std::uint64_t>(writerCount));
  EXPECT_TRUE(rows[0].conflict);

  const auto values = coordinator.values(file, field);
  ASSERT_EQ(values.size(), static_cast<std::size_t>(writerCount));
  for (int i = 0; i < writerCount; ++i) {
    EXPECT_TRUE(hasValue(values, "value-" + std::to_string(i)));
  }

  const auto records = coordinator.mergeRecords();
  ASSERT_EQ(records.size(), static_cast<std::size_t>(writerCount - 1));
  for (const auto& record : records) {
    EXPECT_EQ(record.file, file);
    EXPECT_EQ(record.field, field);
    EXPECT_TRUE(record.conflict);
    EXPECT_EQ(record.status, Exiv2::MetadataWriteStatus::conflict);
  }
}

TEST(MetadataWriteCoordinator, ExternalFileModificationIsDetectedAndMerged) {
  const std::string path = uniquePath(".bin");
  {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(file.is_open());
    file << "original";
  }

  Exiv2::MetadataWriteCoordinator coordinator;
  Exiv2::MetadataWriteRequest request;
  request.file = path;
  request.field = "Xmp.dc.title";
  request.writer = "import-a";
  request.value = "original-title";

  const auto initial = coordinator.write(request);
  ASSERT_EQ(initial.status, Exiv2::MetadataWriteStatus::written);

  {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(file.is_open());
    file << "changed externally with a different file size";
  }

  request.writer = "import-b";
  request.value = "replacement-title";
  const auto result = coordinator.write(request);

  EXPECT_EQ(result.status, Exiv2::MetadataWriteStatus::externalModification);
  EXPECT_TRUE(result.externalModification);
  EXPECT_TRUE(result.row.conflict);
  EXPECT_TRUE(hasValue(result.values, "original-title"));
  EXPECT_TRUE(hasValue(result.values, "replacement-title"));
  ASSERT_EQ(result.values.size(), 2U);

  const auto records = coordinator.mergeRecords();
  ASSERT_EQ(records.size(), 1U);
  EXPECT_EQ(records[0].status, Exiv2::MetadataWriteStatus::externalModification);
  EXPECT_TRUE(records[0].conflict);

  fs::remove(path);
}

TEST(MetadataWriteCoordinator, LockTimeoutNeverChangesTheTable) {
  Exiv2::MetadataWriteCoordinator coordinator;
  const std::string file = "/batch/import/locked.jpg";
  const std::string field = "Iptc.Application2.Caption";

  auto guard = coordinator.tryLock(file, field, std::chrono::seconds(1));
  ASSERT_TRUE(guard.has_value());
  ASSERT_TRUE(*guard);

  Exiv2::MetadataWriteResult timedOut;
  std::thread contender([&] {
    Exiv2::MetadataWriteRequest request;
    request.file = file;
    request.field = field;
    request.writer = "blocked-writer";
    request.value = "blocked";
    request.lockTimeout = std::chrono::milliseconds(2);
    timedOut = coordinator.write(request);
  });
  contender.join();

  guard->unlock();
  EXPECT_FALSE(*guard);

  EXPECT_EQ(timedOut.status, Exiv2::MetadataWriteStatus::lockTimeout);
  EXPECT_FALSE(timedOut.success());
  EXPECT_TRUE(coordinator.table().empty());
  EXPECT_TRUE(coordinator.values(file, field).empty());

  Exiv2::MetadataWriteRequest request;
  request.file = file;
  request.field = field;
  request.writer = "after-timeout";
  request.value = "committed";
  const auto result = coordinator.write(request);
  EXPECT_EQ(result.status, Exiv2::MetadataWriteStatus::written);
  EXPECT_EQ(result.row.version, 1U);
}

TEST(MetadataWriteCoordinator, SameWriterRevisionUpdatesWithoutConflict) {
  Exiv2::MetadataWriteCoordinator coordinator;
  const std::string file = "/batch/import/self-revision.jpg";
  const std::string field = "Exif.Photo.Artist";

  Exiv2::MetadataWriteRequest request;
  request.file = file;
  request.field = field;
  request.writer = "same-writer";
  request.value = "first-artist";
  const auto first = coordinator.write(request);
  ASSERT_EQ(first.status, Exiv2::MetadataWriteStatus::written);

  request.value = "revised-artist";
  const auto revised = coordinator.write(request);
  EXPECT_EQ(revised.status, Exiv2::MetadataWriteStatus::written);
  EXPECT_FALSE(revised.row.conflict);
  EXPECT_EQ(revised.row.value, "revised-artist");
  EXPECT_EQ(revised.row.version, 2U);
  ASSERT_EQ(revised.values.size(), 1U);
  EXPECT_EQ(revised.values[0].value, "revised-artist");
}

TEST(MetadataWriteCoordinator, ReservationGuardAlsoCoversSameThreadRecordAndSnapshot) {
  Exiv2::MetadataWriteCoordinator coordinator;
  const std::string file = "/batch/import/reserved.jpg";
  const std::string field = "Xmp.dc.description";

  auto guard = coordinator.tryLock(file, field, std::chrono::seconds(1));
  ASSERT_TRUE(guard.has_value());
  ASSERT_TRUE(*guard);

  Exiv2::MetadataWriteRequest request;
  request.file = file;
  request.field = field;
  request.writer = "reserved-writer";
  request.value = "reserved-value";
  const auto result = coordinator.write(request);
  EXPECT_EQ(result.status, Exiv2::MetadataWriteStatus::written);

  const auto rows = coordinator.table();
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(rows[0].field, field);
  EXPECT_TRUE(*guard);
  guard->unlock();
}

TEST(MetadataWriteCoordinator, EmptyValueIsARealConflictValue) {
  Exiv2::MetadataWriteCoordinator coordinator;
  const std::string file = "/batch/import/empty-value.jpg";
  const std::string field = "Exif.Photo.ImageDescription";

  Exiv2::MetadataWriteRequest request;
  request.file = file;
  request.field = field;
  request.writer = "empty-writer";
  request.value = "";

  const auto empty = coordinator.write(request);
  ASSERT_EQ(empty.status, Exiv2::MetadataWriteStatus::written);
  EXPECT_EQ(empty.row.value, "");
  ASSERT_EQ(empty.values.size(), 1U);
  EXPECT_EQ(empty.values[0].value, "");

  request.writer = "nonempty-writer";
  request.value = "description";
  const auto conflict = coordinator.write(request);
  EXPECT_EQ(conflict.status, Exiv2::MetadataWriteStatus::conflict);
  EXPECT_TRUE(conflict.row.conflict);
  EXPECT_TRUE(hasValue(conflict.values, ""));
  EXPECT_TRUE(hasValue(conflict.values, "description"));
  ASSERT_EQ(conflict.values.size(), 2U);

  request.writer = "empty-writer-again";
  request.value = "";
  const auto stillConflicted = coordinator.write(request);
  EXPECT_EQ(stillConflicted.status, Exiv2::MetadataWriteStatus::conflict);
  EXPECT_TRUE(stillConflicted.row.conflict);
  ASSERT_EQ(stillConflicted.values.size(), 2U);
}

TEST(MetadataWriteCoordinator, TenThousandFilesCompleteWithinTwoSeconds) {
  constexpr int fileCount = 10000;
  constexpr int threadCount = 8;
  Exiv2::MetadataWriteCoordinator coordinator;
  std::atomic<bool> go{false};
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  threads.reserve(threadCount);

  for (int thread = 0; thread < threadCount; ++thread) {
    threads.emplace_back([&, thread] {
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (int index = thread; index < fileCount; index += threadCount) {
        Exiv2::MetadataWriteRequest request;
        request.file = "/batch/import/perf-" + std::to_string(index) + ".jpg";
        request.field = "Exif.Image.ImageDescription";
        request.writer = "perf-writer-" + std::to_string(thread);
        request.value = "batch-" + std::to_string(index);
        const auto result = coordinator.write(request);
        if (result.status != Exiv2::MetadataWriteStatus::written) {
          ++failures;
        }
      }
    });
  }

  const auto start = std::chrono::steady_clock::now();
  go.store(true, std::memory_order_release);
  for (auto& thread : threads) {
    thread.join();
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start);

  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(coordinator.table().size(), static_cast<std::size_t>(fileCount));
  EXPECT_LT(elapsed.count(), 2000) << "10,000 concurrent file writes took " << elapsed.count() << " ms";
}
