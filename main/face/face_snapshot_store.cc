#include "face_snapshot_store.h"

#include <sys/stat.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>

#include <cJSON.h>
#include <esp_log.h>
#include <esp_spiffs.h>
#include <linux/videodev2.h>

#include "display/lvgl_display/jpg/image_to_jpeg.h"

namespace {
constexpr char TAG[] = "FaceSnapshotStore";

size_t WriteJpegChunk(void *arg, size_t /*index*/, const void *data, size_t len) {
    auto *file = static_cast<FILE *>(arg);
    if (file == nullptr || data == nullptr || len == 0) {
        return 0;
    }
    return fwrite(data, 1, len, file);
}
}  // namespace

FaceSnapshotStore &FaceSnapshotStore::GetInstance() {
    static FaceSnapshotStore instance;
    return instance;
}

void FaceSnapshotStore::SetStorageRoot(const std::string &base_path) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (base_path.empty()) {
        base_path_ = "/face_data";
    } else {
        base_path_ = base_path;
        if (!base_path_.empty() && base_path_.back() == '/') {
            base_path_.pop_back();
        }
    }
    metadata_loaded_ = false;
    snapshots_.clear();
}

void FaceSnapshotStore::SetCleanupStrategy(CleanupStrategy strategy) {
    std::lock_guard<std::mutex> lock(mutex_);
    cleanup_strategy_ = strategy;
    ESP_LOGI(TAG, "Cleanup strategy set to: %s",
             strategy == CleanupStrategy::FIFO ? "FIFO" : "LRU");
}

FaceSnapshotStore::CleanupStrategy FaceSnapshotStore::GetCleanupStrategy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cleanup_strategy_;
}

std::string FaceSnapshotStore::GetSnapshotPath(int face_id) const {
    char path[64];
    snprintf(path, sizeof(path), "%s/face_%d.jpg", base_path_.c_str(), face_id);
    return std::string(path);
}

std::string FaceSnapshotStore::GetTempSnapshotPath(int face_id) const {
    char path[64];
    snprintf(path, sizeof(path), "%s/.face_%d.tmp", base_path_.c_str(), face_id);
    return std::string(path);
}

esp_err_t FaceSnapshotStore::SaveSnapshot(const uint8_t *data, size_t len, uint16_t width,
                                          uint16_t height, uint32_t format, int face_id) {
    if (data == nullptr || len == 0 || face_id < 0) {
        ESP_LOGE(TAG, "Invalid frame data or face_id provided");
        return ESP_ERR_INVALID_ARG;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    if (LoadMetadataLocked() != ESP_OK) {
        ESP_LOGW(TAG, "Failed to load metadata, continuing anyway");
    }

    size_t free_space = GetPartitionFreeSpaceUnlocked();
    while (free_space < kMinFreeSpace && !snapshots_.empty()) {
        ESP_LOGW(TAG, "Low space (%zu KB free), removing snapshot via %s strategy",
                 free_space / 1024, cleanup_strategy_ == CleanupStrategy::FIFO ? "FIFO" : "LRU");
        esp_err_t err = CleanupSnapshotLocked();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to cleanup snapshot");
            break;
        }
        free_space = GetPartitionFreeSpaceUnlocked();
    }

    int jpeg_quality = DetermineJpegQuality(free_space);
    ESP_LOGD(TAG, "Using JPEG quality %d (free space: %u KB)", jpeg_quality, free_space / 1024);

    std::string temp_path = GetTempSnapshotPath(face_id);
    FILE *file = fopen(temp_path.c_str(), "wb");
    if (file == nullptr) {
        ESP_LOGE(TAG, "Failed to open %s for writing", temp_path.c_str());
        return ESP_FAIL;
    }

    // image_to_jpeg_cb uses V4L2 formats directly (v4l2_pix_fmt_t)
    bool ok = image_to_jpeg_cb(const_cast<uint8_t *>(data), len, width, height, format,
                               jpeg_quality, WriteJpegChunk, file);
    fclose(file);

    if (!ok) {
        ESP_LOGE(TAG, "JPEG encoding failed while saving snapshot");
        std::remove(temp_path.c_str());
        return ESP_FAIL;
    }

    // Get file size
    struct stat st;
    if (stat(temp_path.c_str(), &st) != 0) {
        ESP_LOGE(TAG, "Failed to stat temp file");
        std::remove(temp_path.c_str());
        return ESP_FAIL;
    }

    std::string final_path = GetSnapshotPath(face_id);
    if (std::rename(temp_path.c_str(), final_path.c_str()) != 0) {
        ESP_LOGE(TAG, "Failed to move snapshot to %s", final_path.c_str());
        std::remove(temp_path.c_str());
        return ESP_FAIL;
    }

    // Update metadata
    time_t now = time(nullptr);
    SnapshotInfo info;
    info.face_id = face_id;
    info.label = DefaultLabel(face_id);
    info.filename = final_path;
    info.file_size = st.st_size;
    info.timestamp = now;
    info.last_access = now;
    info.jpeg_quality = jpeg_quality;

    snapshots_[face_id] = info;

    ESP_LOGD(TAG, "Saved snapshot for face ID %d (%u KB, Q=%d, total: %zu faces)", face_id,
             st.st_size / 1024, jpeg_quality, snapshots_.size());

    return PersistMetadataLocked();
}

std::string FaceSnapshotStore::GetLabel(int face_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (LoadMetadataLocked() != ESP_OK) {
        return DefaultLabel(face_id);
    }
    UpdateAccessTimeUnlocked(face_id);  // Update LRU timestamp
    auto it = snapshots_.find(face_id);
    if (it != snapshots_.end() && !it->second.label.empty()) {
        return it->second.label;
    }
    return DefaultLabel(face_id);
}

esp_err_t FaceSnapshotStore::SetLabel(int face_id, const std::string &label) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (LoadMetadataLocked() != ESP_OK) {
        return ESP_FAIL;
    }

    auto it = snapshots_.find(face_id);
    if (it == snapshots_.end()) {
        ESP_LOGW(TAG, "No snapshot found for face ID %d", face_id);
        return ESP_ERR_NOT_FOUND;
    }

    it->second.label = label;
    return PersistMetadataLocked();
}

bool FaceSnapshotStore::HasSnapshot(int face_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (LoadMetadataLocked() != ESP_OK) {
        return false;
    }
    UpdateAccessTimeUnlocked(face_id);  // Update LRU timestamp
    return snapshots_.find(face_id) != snapshots_.end();
}

std::string FaceSnapshotStore::SnapshotPath(int face_id) const {
    UpdateAccessTimeUnlocked(face_id);  // Update LRU timestamp
    return GetSnapshotPath(face_id);
}

size_t FaceSnapshotStore::GetSnapshotCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    LoadMetadataLocked();
    return snapshots_.size();
}

std::map<int, FaceSnapshotStore::SnapshotInfo> FaceSnapshotStore::GetAllSnapshots() const {
    std::lock_guard<std::mutex> lock(mutex_);
    LoadMetadataLocked();
    return snapshots_;
}

esp_err_t FaceSnapshotStore::DeleteSnapshot(int face_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (LoadMetadataLocked() != ESP_OK) {
        return ESP_FAIL;
    }

    std::string path = GetSnapshotPath(face_id);
    std::remove(path.c_str());

    snapshots_.erase(face_id);

    return PersistMetadataLocked();
}

esp_err_t FaceSnapshotStore::PersistMetadataLocked() const {
    cJSON *root = cJSON_CreateObject();
    if (root == nullptr) {
        ESP_LOGE(TAG, "Failed to create JSON object");
        return ESP_ERR_NO_MEM;
    }

    // Create snapshots array
    cJSON *snapshots_array = cJSON_CreateArray();
    if (snapshots_array == nullptr) {
        cJSON_Delete(root);
        ESP_LOGE(TAG, "Failed to create snapshots array");
        return ESP_ERR_NO_MEM;
    }

    for (const auto &[id, info] : snapshots_) {
        cJSON *item = cJSON_CreateObject();
        if (item) {
            cJSON_AddNumberToObject(item, "face_id", info.face_id);
            cJSON_AddStringToObject(item, "label", info.label.c_str());
            cJSON_AddStringToObject(item, "filename", info.filename.c_str());
            cJSON_AddNumberToObject(item, "file_size", info.file_size);
            cJSON_AddNumberToObject(item, "timestamp", info.timestamp);
            cJSON_AddNumberToObject(item, "last_access", info.last_access);
            cJSON_AddNumberToObject(item, "jpeg_quality", info.jpeg_quality);
            cJSON_AddItemToArray(snapshots_array, item);
        }
    }

    cJSON_AddItemToObject(root, "snapshots", snapshots_array);
    cJSON_AddNumberToObject(root, "count", snapshots_.size());

    char *json_data = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json_data == nullptr) {
        ESP_LOGE(TAG, "Failed to serialize metadata JSON");
        return ESP_ERR_NO_MEM;
    }

    std::string metadata_path = base_path_ + "/faces_metadata.json";
    FILE *file = fopen(metadata_path.c_str(), "wb");
    if (file == nullptr) {
        ESP_LOGE(TAG, "Failed to open %s for writing", metadata_path.c_str());
        cJSON_free(json_data);
        return ESP_FAIL;
    }

    size_t written = fwrite(json_data, 1, strlen(json_data), file);
    fclose(file);
    cJSON_free(json_data);

    if (written == 0) {
        ESP_LOGE(TAG, "Failed to write metadata to %s", metadata_path.c_str());
        return ESP_FAIL;
    }

    ESP_LOGD(TAG, "Saved metadata for %u faces", snapshots_.size());
    return ESP_OK;
}

esp_err_t FaceSnapshotStore::LoadMetadataLocked() const {
    if (metadata_loaded_) {
        return ESP_OK;
    }

    std::string metadata_path = base_path_ + "/faces_metadata.json";
    FILE *file = fopen(metadata_path.c_str(), "rb");
    if (file == nullptr) {
        ESP_LOGD(TAG, "Metadata %s not found, starting fresh", metadata_path.c_str());
        snapshots_.clear();
        metadata_loaded_ = true;
        return ESP_OK;
    }

    fseek(file, 0, SEEK_END);
    long length = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (length <= 0 || length > 65536) {  // Increased limit for multiple snapshots
        ESP_LOGW(TAG, "Metadata file has unexpected size %ld", length);
        fclose(file);
        snapshots_.clear();
        metadata_loaded_ = true;
        return ESP_OK;
    }

    std::string buffer(static_cast<size_t>(length), '\0');
    size_t read = fread(buffer.data(), 1, buffer.size(), file);
    fclose(file);
    if (read != buffer.size()) {
        ESP_LOGW(TAG, "Failed to read entire metadata file");
        snapshots_.clear();
        metadata_loaded_ = true;
        return ESP_OK;
    }

    cJSON *root = cJSON_ParseWithLength(buffer.c_str(), buffer.size());
    if (root == nullptr) {
        ESP_LOGW(TAG, "Metadata JSON parse failed");
        snapshots_.clear();
        metadata_loaded_ = true;
        return ESP_OK;
    }

    const cJSON *snapshots_array = cJSON_GetObjectItemCaseSensitive(root, "snapshots");
    if (cJSON_IsArray(snapshots_array)) {
        snapshots_.clear();
        const cJSON *item = nullptr;
        cJSON_ArrayForEach(item, snapshots_array) {
            const cJSON *face_id_item = cJSON_GetObjectItemCaseSensitive(item, "face_id");
            const cJSON *label_item = cJSON_GetObjectItemCaseSensitive(item, "label");
            const cJSON *filename_item = cJSON_GetObjectItemCaseSensitive(item, "filename");
            const cJSON *file_size_item = cJSON_GetObjectItemCaseSensitive(item, "file_size");
            const cJSON *timestamp_item = cJSON_GetObjectItemCaseSensitive(item, "timestamp");
            const cJSON *last_access_item = cJSON_GetObjectItemCaseSensitive(item, "last_access");
            const cJSON *quality_item = cJSON_GetObjectItemCaseSensitive(item, "jpeg_quality");

            if (cJSON_IsNumber(face_id_item)) {
                SnapshotInfo info;
                info.face_id = face_id_item->valueint;
                info.label = cJSON_IsString(label_item) ? label_item->valuestring : "";
                info.filename = cJSON_IsString(filename_item) ? filename_item->valuestring : "";
                info.file_size = cJSON_IsNumber(file_size_item) ? file_size_item->valueint : 0;
                info.timestamp = cJSON_IsNumber(timestamp_item) ? timestamp_item->valueint : 0;
                info.last_access =
                    cJSON_IsNumber(last_access_item) ? last_access_item->valueint : info.timestamp;
                info.jpeg_quality = cJSON_IsNumber(quality_item) ? quality_item->valueint : 80;

                snapshots_[info.face_id] = info;
            }
        }
        ESP_LOGD(TAG, "Loaded metadata for %u faces", snapshots_.size());
    }

    cJSON_Delete(root);
    metadata_loaded_ = true;
    return ESP_OK;
}

std::string FaceSnapshotStore::DefaultLabel(int face_id) const {
    if (face_id < 0) {
        return std::string();
    }
    return "Face #" + std::to_string(face_id);
}

esp_err_t FaceSnapshotStore::CleanupSnapshotLocked() {
    if (snapshots_.empty()) {
        return ESP_ERR_NOT_FOUND;
    }

    auto victim = snapshots_.begin();

    if (cleanup_strategy_ == CleanupStrategy::FIFO) {
        // Find oldest snapshot by creation timestamp
        for (auto it = snapshots_.begin(); it != snapshots_.end(); ++it) {
            if (it->second.timestamp < victim->second.timestamp) {
                victim = it;
            }
        }
        ESP_LOGI(TAG, "FIFO: Removing face ID %d (created: %ld)", victim->first,
                 victim->second.timestamp);
    } else {
        // LRU: Find least recently accessed snapshot
        for (auto it = snapshots_.begin(); it != snapshots_.end(); ++it) {
            if (it->second.last_access < victim->second.last_access) {
                victim = it;
            }
        }
        ESP_LOGI(TAG, "LRU: Removing face ID %d (last access: %ld, idle: %ld sec)", victim->first,
                 victim->second.last_access, time(nullptr) - victim->second.last_access);
    }

    // Delete the file
    const std::string path = GetSnapshotPath(victim->first);
    if (std::remove(path.c_str()) != 0) {
        ESP_LOGW(TAG, "Failed to delete snapshot file %s", path.c_str());
    }

    // Remove from map
    snapshots_.erase(victim);

    // Persist updated metadata
    return PersistMetadataLocked();
}

int FaceSnapshotStore::DetermineJpegQuality(size_t free_space) const {
    // Adaptive quality based on available space
    if (free_space > kLowSpace * 2) {
        return kQualityHigh;  // Plenty of space: 85% quality
    } else if (free_space > kLowSpace) {
        return kQualityMedium;  // Moderate space: 70% quality
    } else if (free_space > kMinFreeSpace) {
        return kQualityLow;  // Low space: 55% quality
    } else {
        return 50;  // Critical space: 50% quality
    }
}

void FaceSnapshotStore::UpdateAccessTimeUnlocked(int face_id) const {
    auto it = snapshots_.find(face_id);
    if (it != snapshots_.end()) {
        it->second.last_access = time(nullptr);
    }
}

size_t FaceSnapshotStore::GetPartitionFreeSpaceUnlocked() const {
    size_t total = 0, used = 0;

    // Try to get SPIFFS info
    esp_err_t err = esp_spiffs_info(nullptr, &total, &used);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to get SPIFFS info: %s", esp_err_to_name(err));
        return 0;
    }

    size_t free = (total > used) ? (total - used) : 0;
    return free;
}
