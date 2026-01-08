#pragma once

#include <esp_err.h>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>

class FaceSnapshotStore {
public:
    enum class CleanupStrategy {
        FIFO,  // First In First Out - remove oldest by creation time
        LRU    // Least Recently Used - remove least recently accessed
    };

    struct SnapshotInfo {
        int face_id;
        std::string label;
        std::string filename;
        size_t file_size;
        time_t timestamp;            // Creation time
        mutable time_t last_access;  // Last access time (for LRU)
        int jpeg_quality;            // JPEG quality used (60-100)
    };

    // Legacy metadata structure for backward compatibility
    struct FaceMetadata {
        int id = -1;
        std::string label;
    };

    static FaceSnapshotStore &GetInstance();

    void SetStorageRoot(const std::string &base_path);
    void SetCleanupStrategy(CleanupStrategy strategy);
    CleanupStrategy GetCleanupStrategy() const;

    esp_err_t SaveSnapshot(const uint8_t *data, size_t len, uint16_t width, uint16_t height,
                           uint32_t format, int face_id);
    std::string GetLabel(int face_id) const;
    esp_err_t SetLabel(int face_id, const std::string &label);
    bool HasSnapshot(int face_id) const;
    std::string SnapshotPath(int face_id) const;
    esp_err_t DeleteSnapshot(int face_id);
    size_t GetSnapshotCount() const;
    std::map<int, SnapshotInfo> GetAllSnapshots() const;

private:
    FaceSnapshotStore() = default;
    esp_err_t PersistMetadataLocked() const;
    esp_err_t LoadMetadataLocked() const;
    esp_err_t CleanupSnapshotLocked();
    int DetermineJpegQuality(size_t free_space) const;
    void UpdateAccessTimeUnlocked(int face_id) const;
    size_t GetPartitionFreeSpaceUnlocked() const;
    std::string DefaultLabel(int face_id) const;
    std::string GetSnapshotPath(int face_id) const;
    std::string GetTempSnapshotPath(int face_id) const;

    mutable std::mutex mutex_;
    mutable bool metadata_loaded_ = false;
    mutable std::map<int, SnapshotInfo> snapshots_;  // face_id -> SnapshotInfo
    std::string base_path_ = "/face_data";
    CleanupStrategy cleanup_strategy_ = CleanupStrategy::LRU;

    static constexpr size_t kMinFreeSpace = 100 * 1024;  // Keep 100KB free
    static constexpr size_t kLowSpace = 200 * 1024;      // Low space threshold
    static constexpr int kQualityHigh = 85;              // High quality JPEG
    static constexpr int kQualityMedium = 70;            // Medium quality JPEG
    static constexpr int kQualityLow = 55;               // Low quality JPEG
};
