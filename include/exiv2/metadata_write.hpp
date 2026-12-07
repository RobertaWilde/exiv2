// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef EXIV2_METADATA_WRITE_HPP
#define EXIV2_METADATA_WRITE_HPP

#include "exiv2lib_export.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Exiv2 {

/*!
  @brief Result state of a coordinated metadata write.
 */
enum class MetadataWriteStatus {
  written,               //!< The value was accepted without a conflict.
  conflict,              //!< A different value already existed; both values were retained.
  externalModification,  //!< The file changed outside the coordinator; both values were retained.
  lockTimeout,           //!< The field lock could not be acquired before the timeout.
  invalidRequest         //!< The request lacked a file, field, or writer identity.
};

/*!
  @brief One value retained for a file field.
 */
struct MetadataValueVersion {
  std::string writer;          //!< Writer that supplied the value.
  std::uint64_t version{};     //!< Metadata write version assigned to this writer.
  std::string value;           //!< The complete value, including an intentionally empty value.
};

/*!
  @brief A row in the file-field-writer-version-conflict table.

  On a conflict, @ref value keeps the first observed value while @ref writer and
  @ref version identify the latest competing write. The complete set of retained
  values is available on the corresponding @ref MetadataWriteResult.
 */
struct MetadataWriteRow {
  std::string file;            //!< File identity.
  std::string field;           //!< Metadata field/key.
  std::string writer;          //!< Latest writer.
  std::uint64_t version{};     //!< Latest version for this file field.
  bool conflict{};             //!< True while more than one value must be reconciled.
  std::string value;           //!< First/current value when there is no conflict.
};

//! The file-field-writer-version-conflict table.
using MetadataWriteTable = std::vector<MetadataWriteRow>;

/*!
  @brief An append-only record describing a conflict merge.
 */
struct MetadataMergeRecord {
  std::string file;            //!< File identity.
  std::string field;           //!< Metadata field/key.
  std::string writer;          //!< Writer that triggered the merge.
  std::uint64_t version{};     //!< Version assigned to the triggering write.
  bool conflict{};             //!< Always true for a merge record.
  MetadataWriteStatus status{MetadataWriteStatus::invalidRequest}; //!< Conflict or external-modification reason.
  std::vector<MetadataValueVersion> values; //!< All distinct values retained.
};

/*!
  @brief Input for a coordinated metadata write.
 */
struct MetadataWriteRequest {
  std::string file;            //!< File identity used for the field lock and revision tracking.
  std::string field;           //!< Metadata field/key.
  std::string writer;          //!< Stable writer identity.
  std::string value;           //!< Value to write. An empty string is a valid value.
  std::chrono::milliseconds lockTimeout{std::chrono::milliseconds(1000)};
  bool detectExternalModification{true};
};

/*!
  @brief Result of a coordinated metadata write.
 */
struct MetadataWriteResult {
  MetadataWriteStatus status{MetadataWriteStatus::invalidRequest};
  bool externalModification{}; //!< True when a file revision change was detected.
  MetadataWriteRow row;        //!< Current file-field-writer-version-conflict row.
  std::vector<MetadataValueVersion> values; //!< Values retained for this field, including both conflict values.

  //! @brief Return true if the value is usable, including a merged conflict.
  [[nodiscard]] bool success() const noexcept {
    return status == MetadataWriteStatus::written || status == MetadataWriteStatus::conflict ||
           status == MetadataWriteStatus::externalModification;
  }
};

class MetadataWriteCoordinator;

/*!
  @brief Move-only RAII guard for an explicitly reserved metadata field.

  The guard shares the same field lock used by @ref MetadataWriteCoordinator::write.
  It can be used when an application must hold the field lock while performing a
  format-specific image update. The owning thread may call
  @ref MetadataWriteCoordinator::write for the same field while the guard is held.
 */
class EXIV2API MetadataFieldLock {
 public:
  MetadataFieldLock(MetadataFieldLock&&) noexcept;
  MetadataFieldLock& operator=(MetadataFieldLock&&) noexcept;
  ~MetadataFieldLock();

  MetadataFieldLock(const MetadataFieldLock&) = delete;
  MetadataFieldLock& operator=(const MetadataFieldLock&) = delete;

  //! @brief Return true while the field lock is held.
  [[nodiscard]] explicit operator bool() const noexcept;
  //! @brief Release the field lock early. Subsequent calls are no-ops.
  void unlock() noexcept;

 private:
  struct Impl;
  explicit MetadataFieldLock(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;

  friend class MetadataWriteCoordinator;
};

/*!
  @brief Coordinates metadata writes with per-file-field locks and conflict merging.

  The coordinator is thread-safe. Each write acquires a lock keyed by
  `(file, field)` before inspecting or changing the table. Different fields and
  different files proceed independently. If another writer supplied a different
  value, or the underlying file changed after its revision was recorded, the
  coordinator keeps every distinct value, sets the conflict flag, and appends a
  merge record rather than allowing the later write to overwrite the earlier one.
 */
class EXIV2API MetadataWriteCoordinator {
 public:
  MetadataWriteCoordinator();
  MetadataWriteCoordinator(MetadataWriteCoordinator&&) noexcept;
  MetadataWriteCoordinator& operator=(MetadataWriteCoordinator&&) noexcept;
  ~MetadataWriteCoordinator();

  MetadataWriteCoordinator(const MetadataWriteCoordinator&) = delete;
  MetadataWriteCoordinator& operator=(const MetadataWriteCoordinator&) = delete;

  /*!
    @brief Lock, inspect, merge, and commit one metadata field value.
    @return The resulting table row plus all retained values. A lock timeout
      never changes the table.
   */
  MetadataWriteResult write(const MetadataWriteRequest& request);

  /*!
    @brief Acquire a field lock before doing a format-specific write.
    @return An empty optional if the timeout expires.
   */
  [[nodiscard]] std::optional<MetadataFieldLock> tryLock(std::string file,
                                                         std::string field,
                                                         std::chrono::milliseconds timeout);

  //! @brief Return a consistent snapshot of the file-field-writer-version-conflict table.
  [[nodiscard]] MetadataWriteTable table() const;
  //! @brief Alias for table().
  [[nodiscard]] MetadataWriteTable rows() const {
    return table();
  }
  //! @brief Return all retained values for one file field.
  [[nodiscard]] std::vector<MetadataValueVersion> values(const std::string& file, const std::string& field) const;
  //! @brief Return an append-only snapshot of merge records, including both conflict values.
  [[nodiscard]] std::vector<MetadataMergeRecord> mergeRecords() const;
  //! @brief Remove all merge records without changing the current table.
  void clearMergeRecords();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace Exiv2

#endif  // EXIV2_METADATA_WRITE_HPP
