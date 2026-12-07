// SPDX-License-Identifier: GPL-2.0-or-later

#include "metadata_write.hpp"

#include <algorithm>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace {
namespace fs = std::filesystem;

struct FileFingerprint {
  bool exists{};
  std::uintmax_t size{};
  fs::file_time_type modified{};

  bool operator==(const FileFingerprint& rhs) const {
    return exists == rhs.exists && (!exists || (size == rhs.size && modified == rhs.modified));
  }
};

struct MetadataFieldKey {
  std::string file;
  std::string field;

  bool operator==(const MetadataFieldKey& rhs) const {
    return file == rhs.file && field == rhs.field;
  }
};

struct MetadataFieldKeyHash {
  std::size_t operator()(const MetadataFieldKey& key) const noexcept {
    const std::size_t h1 = std::hash<std::string>{}(key.file);
    const std::size_t h2 = std::hash<std::string>{}(key.field);
    return h1 ^ (h2 + 0x9e3779b9U + (h1 << 6U) + (h1 >> 2U));
  }
};

struct MetadataFileRevision {
  std::mutex mutex;
  bool initialized{};
  FileFingerprint fingerprint;
  std::uint64_t generation{};
};

using MetadataFieldMutex = std::recursive_timed_mutex;

struct MetadataFieldState {
  MetadataFieldMutex mutex;
  std::string value;
  std::string writer;
  std::uint64_t version{};
  bool conflict{};
  std::uint64_t seenFileGeneration{};
  std::vector<Exiv2::MetadataValueVersion> values;
};

FileFingerprint fingerprintFile(const std::string& path) {
  FileFingerprint fingerprint;
  std::error_code ec;
  const auto status = fs::status(path, ec);
  if (ec || !fs::exists(status)) {
    return fingerprint;
  }

  fingerprint.exists = true;
  fingerprint.size = fs::file_size(path, ec);
  if (ec) {
    return {};
  }
  fingerprint.modified = fs::last_write_time(path, ec);
  if (ec) {
    return {};
  }
  return fingerprint;
}

bool containsValue(const std::vector<Exiv2::MetadataValueVersion>& values, const std::string& value) {
  return std::any_of(values.begin(), values.end(), [&value](const Exiv2::MetadataValueVersion& item) {
    return item.value == value;
  });
}

bool containsOtherWriter(const std::vector<Exiv2::MetadataValueVersion>& values, const std::string& writer) {
  return std::any_of(values.begin(), values.end(),
                     [&writer](const Exiv2::MetadataValueVersion& item) {
                       return item.writer != writer;
                     });
}

Exiv2::MetadataWriteRow makeRow(const MetadataFieldKey& key, const MetadataFieldState& state) {
  return Exiv2::MetadataWriteRow{key.file, key.field, state.writer, state.version, state.conflict, state.value};
}
}  // namespace

namespace Exiv2 {

struct MetadataFieldLock::Impl {
  std::shared_ptr<MetadataFieldState> state;
  std::unique_lock<MetadataFieldMutex> lock;
};

MetadataFieldLock::MetadataFieldLock(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {
}

MetadataFieldLock::MetadataFieldLock(MetadataFieldLock&&) noexcept = default;

MetadataFieldLock& MetadataFieldLock::operator=(MetadataFieldLock&&) noexcept = default;

MetadataFieldLock::~MetadataFieldLock() = default;

MetadataFieldLock::operator bool() const noexcept {
  return impl_ && impl_->lock.owns_lock();
}

void MetadataFieldLock::unlock() noexcept {
  if (impl_ && impl_->lock.owns_lock()) {
    impl_->lock.unlock();
  }
}

struct MetadataWriteCoordinator::Impl {
  std::shared_ptr<MetadataFieldState> fieldState(const MetadataFieldKey& key) {
    std::lock_guard<std::mutex> lock(mapMutex);
    auto pos = fields.find(key);
    if (pos == fields.end()) {
      pos = fields.emplace(key, std::make_shared<MetadataFieldState>()).first;
    }
    return pos->second;
  }

  std::shared_ptr<MetadataFileRevision> fileRevision(const std::string& file) {
    std::lock_guard<std::mutex> lock(mapMutex);
    auto pos = files.find(file);
    if (pos == files.end()) {
      pos = files.emplace(file, std::make_shared<MetadataFileRevision>()).first;
    }
    return pos->second;
  }

  void appendMergeRecord(const MetadataWriteResult& result) {
    MetadataMergeRecord record;
    record.file = result.row.file;
    record.field = result.row.field;
    record.writer = result.row.writer;
    record.version = result.row.version;
    record.conflict = true;
    record.status = result.status;
    record.values = result.values;

    std::lock_guard<std::mutex> lock(mergeMutex);
    mergeRecords.emplace_back(std::move(record));
  }

  mutable std::mutex mapMutex;
  std::unordered_map<MetadataFieldKey, std::shared_ptr<MetadataFieldState>, MetadataFieldKeyHash> fields;
  std::unordered_map<std::string, std::shared_ptr<MetadataFileRevision>> files;

  mutable std::mutex mergeMutex;
  std::vector<MetadataMergeRecord> mergeRecords;
};

MetadataWriteCoordinator::MetadataWriteCoordinator() : impl_(std::make_unique<Impl>()) {
}

MetadataWriteCoordinator::MetadataWriteCoordinator(MetadataWriteCoordinator&&) noexcept = default;

MetadataWriteCoordinator& MetadataWriteCoordinator::operator=(MetadataWriteCoordinator&&) noexcept = default;

MetadataWriteCoordinator::~MetadataWriteCoordinator() = default;

MetadataWriteResult MetadataWriteCoordinator::write(const MetadataWriteRequest& request) {
  MetadataWriteResult result;
  result.row.file = request.file;
  result.row.field = request.field;
  result.row.writer = request.writer;

  if (request.file.empty() || request.field.empty() || request.writer.empty()) {
    result.status = MetadataWriteStatus::invalidRequest;
    return result;
  }

  const MetadataFieldKey key{request.file, request.field};
  const auto field = impl_->fieldState(key);
  const auto timeout = request.lockTimeout.count() < 0 ? std::chrono::milliseconds(0) : request.lockTimeout;
  if (!field->mutex.try_lock_for(timeout)) {
    result.status = MetadataWriteStatus::lockTimeout;
    return result;
  }
  std::unique_lock<MetadataFieldMutex> lock(field->mutex, std::adopt_lock);

  const auto currentFingerprint =
      request.detectExternalModification ? fingerprintFile(request.file) : FileFingerprint{};
  const auto revision = request.detectExternalModification ? impl_->fileRevision(request.file) : nullptr;

  bool fileChanged = false;
  std::uint64_t fileGeneration = 0;
  if (revision) {
    std::lock_guard<std::mutex> revisionLock(revision->mutex);
    if (!revision->initialized) {
      revision->initialized = true;
      revision->fingerprint = currentFingerprint;
    } else if (!(revision->fingerprint == currentFingerprint)) {
      revision->fingerprint = currentFingerprint;
      ++revision->generation;
      fileChanged = true;
    }
    fileGeneration = revision->generation;
  }

  const bool externalModification = revision && (fileChanged || field->seenFileGeneration != fileGeneration);
  const std::uint64_t nextVersion = field->version + 1;
  const MetadataValueVersion candidate{request.writer, nextVersion, request.value};
  const bool hadValue = field->version != 0;
  const bool differentValue = hadValue && !containsValue(field->values, request.value);
  const bool differentWriter = differentValue && containsOtherWriter(field->values, request.writer);

  if (!hadValue) {
    field->value = request.value;
    field->values = {candidate};
  } else if (externalModification || differentWriter || field->conflict) {
    field->conflict = true;
    if (!containsValue(field->values, request.value)) {
      field->values.emplace_back(candidate);
    }
  } else {
    field->value = request.value;
    field->values = {candidate};
  }

  field->writer = request.writer;
  field->version = nextVersion;
  if (revision) {
    field->seenFileGeneration = fileGeneration;
  }

  result.externalModification = externalModification;
  result.row = makeRow(key, *field);
  result.values = field->values;

  if (externalModification) {
    result.status = MetadataWriteStatus::externalModification;
  } else if (field->conflict) {
    result.status = MetadataWriteStatus::conflict;
  } else {
    result.status = MetadataWriteStatus::written;
  }

  if (result.status == MetadataWriteStatus::conflict ||
      result.status == MetadataWriteStatus::externalModification) {
    impl_->appendMergeRecord(result);
  }
  lock.unlock();
  return result;
}

std::optional<MetadataFieldLock> MetadataWriteCoordinator::tryLock(std::string file,
                                                                   std::string field,
                                                                   std::chrono::milliseconds timeout) {
  if (file.empty() || field.empty()) {
    return std::nullopt;
  }

  const MetadataFieldKey key{std::move(file), std::move(field)};
  const auto state = impl_->fieldState(key);
  const auto effectiveTimeout = timeout.count() < 0 ? std::chrono::milliseconds(0) : timeout;
  if (!state->mutex.try_lock_for(effectiveTimeout)) {
    return std::nullopt;
  }

  auto impl = std::make_unique<MetadataFieldLock::Impl>();
  impl->state = state;
  impl->lock = std::unique_lock<MetadataFieldMutex>(state->mutex, std::adopt_lock);
  return MetadataFieldLock(std::move(impl));
}

MetadataWriteTable MetadataWriteCoordinator::table() const {
  std::vector<std::pair<MetadataFieldKey, std::shared_ptr<MetadataFieldState>>> entries;
  {
    std::lock_guard<std::mutex> lock(impl_->mapMutex);
    entries.reserve(impl_->fields.size());
    for (const auto& item : impl_->fields) {
      entries.emplace_back(item.first, item.second);
    }
  }

  MetadataWriteTable rows;
  rows.reserve(entries.size());
  for (const auto& item : entries) {
    std::lock_guard<MetadataFieldMutex> lock(item.second->mutex);
    if (item.second->version != 0) {
      rows.emplace_back(makeRow(item.first, *item.second));
    }
  }
  std::sort(rows.begin(), rows.end(), [](const MetadataWriteRow& lhs, const MetadataWriteRow& rhs) {
    return lhs.file < rhs.file || (lhs.file == rhs.file && lhs.field < rhs.field);
  });
  return rows;
}

std::vector<MetadataValueVersion> MetadataWriteCoordinator::values(const std::string& file,
                                                                   const std::string& field) const {
  const MetadataFieldKey key{file, field};
  std::shared_ptr<MetadataFieldState> state;
  {
    std::lock_guard<std::mutex> lock(impl_->mapMutex);
    const auto pos = impl_->fields.find(key);
    if (pos == impl_->fields.end()) {
      return {};
    }
    state = pos->second;
  }

  std::lock_guard<MetadataFieldMutex> lock(state->mutex);
  return state->values;
}

std::vector<MetadataMergeRecord> MetadataWriteCoordinator::mergeRecords() const {
  std::lock_guard<std::mutex> lock(impl_->mergeMutex);
  return impl_->mergeRecords;
}

void MetadataWriteCoordinator::clearMergeRecords() {
  std::lock_guard<std::mutex> lock(impl_->mergeMutex);
  impl_->mergeRecords.clear();
}

}  // namespace Exiv2
