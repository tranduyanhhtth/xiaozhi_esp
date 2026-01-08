#include "image_service.h"
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <cstring>
#include "display/lvgl_display/lvgl_image.h"
#include "esp_jpeg_common.h"
#include "esp_jpeg_dec.h"

#define TAG "ImageService"

#define MAX_IMAGE_WIDTH 640
#define MAX_IMAGE_HEIGHT 480
#define BYTES_PER_PIXEL 2  // RGB565

ImageService::ImageService() {
    event_group_ = xEventGroupCreate();
    last_cleanup_time_ = std::chrono::steady_clock::now();
}

ImageService::~ImageService() {
    if (!service_stopped_) {
        ESP_LOGW(TAG, "ImageService destroyed without explicit Stop() call - forcing cleanup");
        Stop();
    }

    CleanupDecoder();

    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
        event_group_ = nullptr;
    }
}

void ImageService::Initialize() { InitializeDecoder(); }

void ImageService::Start() {
    ESP_LOGI(TAG, "Starting ImageService");
    service_stopped_ = false;
    xEventGroupClearBits(event_group_, IS_EVENT_RECEIVE_NOT_EMPTY | IS_EVENT_DECODE_NOT_EMPTY |
                                           IS_EVENT_SERVICE_STOPPED);

    xTaskCreate(
        [](void* arg) {
            ImageService* image_service = (ImageService*)arg;
            image_service->ReceiveTask();
            vTaskDelete(NULL);
        },
        "image_receive", 2048 * 3, this, 5, &receive_task_handle_);

    xTaskCreate(
        [](void* arg) {
            ImageService* image_service = (ImageService*)arg;
            image_service->DecodeTask();
            vTaskDelete(NULL);
        },
        "image_decode", 2048 * 4, this, 4, &decode_task_handle_);

    ESP_LOGI(TAG, "ImageService started");
}

void ImageService::Stop() {
    ESP_LOGI(TAG, "Stopping ImageService");
    service_stopped_ = true;
    xEventGroupSetBits(event_group_, IS_EVENT_SERVICE_STOPPED);

    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        receive_queue_.clear();
        assembly_map_.clear();
        decode_queue_.clear();
        display_queue_.clear();
        queue_cv_.notify_all();
    }

    // Wait for tasks to finish
    if (receive_task_handle_ != nullptr) {
        // Give task time to exit gracefully
        for (int i = 0; i < 10 && eTaskGetState(receive_task_handle_) != eDeleted; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        receive_task_handle_ = nullptr;
    }

    if (decode_task_handle_ != nullptr) {
        // Give task time to exit gracefully
        for (int i = 0; i < 10 && eTaskGetState(decode_task_handle_) != eDeleted; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        decode_task_handle_ = nullptr;
    }

    ESP_LOGI(TAG, "ImageService stopped");
}

bool ImageService::PushPacketToReceiveQueue(std::unique_ptr<ImageStreamPacket> packet) {
    std::unique_lock<std::mutex> lock(queue_mutex_);

    if (receive_queue_.size() >= MAX_RECEIVE_PACKETS_IN_QUEUE) {
        ESP_LOGW(TAG, "Receive queue full, dropping packet (size=%u)", packet->payload.size());
        statistics_.dropped_packets++;
        return false;
    }

    auto task = std::make_unique<ImageStreamTask>();
    task->sequence_id = ++last_sequence_id_;
    task->total_packets = 1;
    task->packet_index = 0;
    task->payload = std::move(packet->payload);
    task->received_time = std::chrono::steady_clock::now();

    receive_queue_.push_back(std::move(task));
    statistics_.received_packets++;

    xEventGroupSetBits(event_group_, IS_EVENT_RECEIVE_NOT_EMPTY);
    queue_cv_.notify_all();

    ESP_LOGD(TAG, "Pushed packet to receive queue (seq=%u, size=%u)", task->sequence_id,
             packet->payload.size());

    return true;
}

std::unique_ptr<DecodedImage> ImageService::PopDecodedImage() {
    std::lock_guard<std::mutex> lock(queue_mutex_);

    if (display_queue_.empty()) {
        return nullptr;
    }

    auto image = std::move(display_queue_.front());
    display_queue_.pop_front();
    statistics_.displayed_images++;
    queue_cv_.notify_all();

    ESP_LOGD(TAG, "Popped decoded image (seq=%u)", image->sequence_id);

    return image;
}

void ImageService::ReceiveTask() {
    ESP_LOGD(TAG, "ReceiveTask started");

    while (true) {
        EventBits_t bits =
            xEventGroupWaitBits(event_group_, IS_EVENT_RECEIVE_NOT_EMPTY | IS_EVENT_SERVICE_STOPPED,
                                pdFALSE, pdFALSE, pdMS_TO_TICKS(IMAGE_CLEANUP_INTERVAL_MS));

        if (service_stopped_) {
            break;
        }

        auto now = std::chrono::steady_clock::now();
        auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_cleanup_time_);
        if (elapsed.count() >= IMAGE_CLEANUP_INTERVAL_MS) {
            CleanupStaleAssemblies();
            last_cleanup_time_ = now;
        }

        if (bits & IS_EVENT_RECEIVE_NOT_EMPTY) {
            std::unique_lock<std::mutex> lock(queue_mutex_);

            if (receive_queue_.empty()) {
                xEventGroupClearBits(event_group_, IS_EVENT_RECEIVE_NOT_EMPTY);
                continue;
            }

            auto task = std::move(receive_queue_.front());
            receive_queue_.pop_front();

            if (receive_queue_.empty()) {
                xEventGroupClearBits(event_group_, IS_EVENT_RECEIVE_NOT_EMPTY);
            }

            lock.unlock();

            ProcessImagePacket(std::move(task));
        }
    }

    ESP_LOGW(TAG, "ReceiveTask stopped");
}

bool ImageService::ProcessImagePacket(std::unique_ptr<ImageStreamTask> task) {
    std::unique_lock<std::mutex> lock(queue_mutex_);

    uint32_t seq_id = task->sequence_id;
    uint32_t total = task->total_packets;
    uint32_t index = task->packet_index;

    if (total == 1 && index == 0) {
        auto assembly = std::make_unique<ImageAssembly>();
        assembly->sequence_id = seq_id;
        assembly->total_packets = 1;
        assembly->received_packets = 1;
        assembly->assembled_data = std::move(task->payload);
        assembly->first_packet_time = task->received_time;

        if (decode_queue_.size() < MAX_DECODE_IMAGES_IN_QUEUE) {
            decode_queue_.push_back(std::move(assembly));
            statistics_.assembled_images++;
            xEventGroupSetBits(event_group_, IS_EVENT_DECODE_NOT_EMPTY);
            queue_cv_.notify_all();
            return true;
        } else {
            ESP_LOGW(TAG, "Decode queue full, dropping single-packet image (seq=%u)", seq_id);
            statistics_.dropped_packets++;
            return false;
        }
    }

    auto it = assembly_map_.find(seq_id);

    if (it == assembly_map_.end()) {
        auto assembly = std::make_unique<ImageAssembly>();
        assembly->sequence_id = seq_id;
        assembly->total_packets = total;
        assembly->received_packets = 0;
        assembly->first_packet_time = task->received_time;

        size_t estimated_size = task->payload.size() * total;
        assembly->assembled_data.reserve(estimated_size);

        it = assembly_map_.insert({seq_id, std::move(assembly)}).first;
        ESP_LOGD(TAG, "Started new image assembly (seq=%u, total=%u)", seq_id, total);
    }

    auto& assembly = it->second;

    if (assembly->packet_map[index]) {
        ESP_LOGW(TAG, "Duplicate packet (seq=%u, idx=%u/%u)", seq_id, index, total);
        return false;
    }

    assembly->packet_map[index] = true;
    assembly->received_packets++;

    assembly->assembled_data.insert(assembly->assembled_data.end(), task->payload.begin(),
                                    task->payload.end());

    ESP_LOGD(TAG, "Packet added to assembly (seq=%u, idx=%u/%u, received=%u)", seq_id, index, total,
             assembly->received_packets);

    if (assembly->IsComplete()) {
        if (decode_queue_.size() < MAX_DECODE_IMAGES_IN_QUEUE) {
            auto completed = std::move(assembly);
            assembly_map_.erase(it);

            decode_queue_.push_back(std::move(completed));
            statistics_.assembled_images++;
            xEventGroupSetBits(event_group_, IS_EVENT_DECODE_NOT_EMPTY);
            queue_cv_.notify_all();

            ESP_LOGD(TAG, "Image assembly complete (seq=%u, size=%u)", seq_id,
                     completed->assembled_data.size());
            return true;
        } else {
            ESP_LOGW(TAG, "Decode queue full, keeping assembly in map (seq=%u)", seq_id);
            return false;
        }
    }

    return true;
}

void ImageService::DecodeTask() {
    ESP_LOGD(TAG, "DecodeTask started");

    while (true) {
        std::unique_lock<std::mutex> lock(queue_mutex_);
        queue_cv_.wait(lock, [this]() { return !decode_queue_.empty() || service_stopped_; });

        if (service_stopped_) {
            break;
        }

        if (decode_queue_.empty()) {
            continue;
        }

        // Wait for decoder to be initialized before processing
        {
            std::lock_guard<std::mutex> decoder_lock(decoder_mutex_);
            if (!jpeg_dec_handle_) {
                lock.unlock();
                ESP_LOGW(TAG, "Decoder not yet initialized, waiting...");
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
        }

        if (display_queue_.size() >= MAX_DISPLAY_IMAGES_IN_QUEUE) {
            queue_cv_.wait(lock, [this]() {
                return display_queue_.size() < MAX_DISPLAY_IMAGES_IN_QUEUE || service_stopped_;
            });

            if (service_stopped_) {
                break;
            }
        }

        auto assembly = std::move(decode_queue_.front());
        decode_queue_.pop_front();

        if (decode_queue_.empty()) {
            xEventGroupClearBits(event_group_, IS_EVENT_DECODE_NOT_EMPTY);
        }

        lock.unlock();

        uint32_t seq_id = assembly->sequence_id;
        ESP_LOGD(TAG, "Decoding JPEG image (seq=%u, size=%u)", seq_id,
                 assembly->assembled_data.size());

        auto lvgl_image = DecodeJpeg(assembly->assembled_data, seq_id);

        if (lvgl_image) {
            auto decoded = std::make_unique<DecodedImage>();
            decoded->sequence_id = assembly->sequence_id;
            decoded->data_size = assembly->assembled_data.size();
            decoded->image = std::move(lvgl_image);

            lock.lock();
            display_queue_.push_back(std::move(decoded));
            statistics_.decoded_images++;
            queue_cv_.notify_all();
            lock.unlock();

            if (callbacks_.on_image_ready) {
                callbacks_.on_image_ready();
            }

            ESP_LOGD(TAG, "Image decoded successfully (seq=%u)", assembly->sequence_id);
        } else {
            statistics_.decode_errors++;
            ESP_LOGE(TAG, "Failed to decode JPEG image (seq=%u)", assembly->sequence_id);

            if (callbacks_.on_decode_error) {
                callbacks_.on_decode_error("Failed to decode image");
            }
        }
    }

    ESP_LOGW(TAG, "DecodeTask stopped");
}

void ImageService::CleanupStaleAssemblies() {
    std::lock_guard<std::mutex> lock(queue_mutex_);

    auto timeout = std::chrono::milliseconds(IMAGE_ASSEMBLY_TIMEOUT_MS);
    auto it = assembly_map_.begin();

    while (it != assembly_map_.end()) {
        if (it->second->IsTimeout(timeout)) {
            ESP_LOGW(TAG, "Removing stale assembly (seq=%u, received=%u/%u)",
                     it->second->sequence_id, it->second->received_packets,
                     it->second->total_packets);
            statistics_.timeout_assemblies++;
            it = assembly_map_.erase(it);
        } else {
            ++it;
        }
    }
}

void ImageService::InitializeDecoder() {
    std::lock_guard<std::mutex> lock(decoder_mutex_);

    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    config.rotate = JPEG_ROTATE_0D;

    jpeg_error_t ret =
        jpeg_dec_open(&config, reinterpret_cast<jpeg_dec_handle_t*>(&jpeg_dec_handle_));
    if (ret != JPEG_ERR_OK) {
        ESP_LOGE(TAG, "Failed to create persistent JPEG decoder: %d", ret);
        jpeg_dec_handle_ = nullptr;
    }

    size_t buffer_size = MAX_IMAGE_WIDTH * MAX_IMAGE_HEIGHT * BYTES_PER_PIXEL;
    for (int i = 0; i < RING_BUFFER_POOL_SIZE; i++) {
        ring_buffers_[i].data = jpeg_calloc_align(buffer_size, 16);
        if (ring_buffers_[i].data) {
            ring_buffers_[i].capacity = buffer_size;
            ring_buffers_[i].in_use.store(false);
            ring_buffers_[i].sequence_id = 0;
            ESP_LOGD(TAG, "Ring buffer %d: allocated %u bytes", i, buffer_size, MAX_IMAGE_WIDTH,
                     MAX_IMAGE_HEIGHT);
        } else {
            ESP_LOGW(TAG, "Failed to allocate ring buffer %d", i);
            ring_buffers_[i].capacity = 0;
        }
    }
}

void ImageService::CleanupDecoder() {
    std::lock_guard<std::mutex> lock(decoder_mutex_);

    if (jpeg_dec_handle_) {
        jpeg_dec_close(static_cast<jpeg_dec_handle_t>(jpeg_dec_handle_));
        jpeg_dec_handle_ = nullptr;
    }

    for (int i = 0; i < RING_BUFFER_POOL_SIZE; i++) {
        if (ring_buffers_[i].data) {
            jpeg_free_align(ring_buffers_[i].data);
            ring_buffers_[i].data = nullptr;
            ring_buffers_[i].capacity = 0;
            ring_buffers_[i].in_use.store(false);
            ring_buffers_[i].sequence_id = 0;
        }
    }

    ESP_LOGI(TAG, "Ring buffer pool freed");
}

RingBufferSlot* ImageService::AcquireRingBuffer(size_t required_size, uint32_t sequence_id) {
    for (int i = 0; i < RING_BUFFER_POOL_SIZE; i++) {
        if (!ring_buffers_[i].in_use.load() && ring_buffers_[i].capacity >= required_size) {
            ring_buffers_[i].in_use.store(true);
            ring_buffers_[i].sequence_id = sequence_id;
            ESP_LOGD(TAG, "Acquired ring buffer %d (%u bytes, seq=%u)", i,
                     ring_buffers_[i].capacity, sequence_id);
            return &ring_buffers_[i];
        }
    }

    ESP_LOGV(TAG, "No ring buffer available (seq=%u), using direct allocation", sequence_id);
    return nullptr;
}

void ImageService::ReleaseRingBuffer(void* buffer_data) {
    std::lock_guard<std::mutex> lock(decoder_mutex_);

    for (int i = 0; i < RING_BUFFER_POOL_SIZE; i++) {
        if (ring_buffers_[i].data == buffer_data) {
            ring_buffers_[i].in_use.store(false);
            ring_buffers_[i].sequence_id = 0;
            ESP_LOGD(TAG, "Released ring buffer %d", i);
            return;
        }
    }

    ESP_LOGW(TAG, "ReleaseRingBuffer called with unknown buffer address");
}

std::unique_ptr<LvglImage> ImageService::DecodeJpeg(const std::vector<uint8_t>& data,
                                                    uint32_t sequence_id) {
    std::lock_guard<std::mutex> lock(decoder_mutex_);

    if (!jpeg_dec_handle_) {
        ESP_LOGE(TAG, "Persistent JPEG decoder not initialized");
        return nullptr;
    }

    jpeg_dec_handle_t jpeg_dec = static_cast<jpeg_dec_handle_t>(jpeg_dec_handle_);

    jpeg_dec_io_t jpeg_io = {};
    jpeg_io.inbuf = const_cast<uint8_t*>(data.data());
    jpeg_io.inbuf_len = static_cast<int>(data.size());

    jpeg_dec_header_info_t out_info = {};
    jpeg_error_t ret = jpeg_dec_parse_header(jpeg_dec, &jpeg_io, &out_info);
    if (ret != JPEG_ERR_OK) {
        ESP_LOGE(TAG, "Failed to parse JPEG header: %d", ret);
        return nullptr;
    }

    ESP_LOGD(TAG, "JPEG dimensions: %dx%d (seq=%u)", out_info.width, out_info.height, sequence_id);

    size_t rgb_size = out_info.width * out_info.height * 2;

    RingBufferSlot* ring_slot = AcquireRingBuffer(rgb_size, sequence_id);
    void* image_data = nullptr;
    bool from_ring_buffer = false;

    if (ring_slot) {
        image_data = ring_slot->data;
        from_ring_buffer = true;
        ESP_LOGI(TAG, "Using ring buffer slot (seq=%u)", sequence_id);
    } else {
        image_data = jpeg_calloc_align(rgb_size, 16);
        if (!image_data) {
            ESP_LOGE(TAG, "Failed to allocate %u bytes for RGB565 image", rgb_size);
            return nullptr;
        }
        ESP_LOGI(TAG, "Using direct allocation (seq=%u)", sequence_id);
    }

    jpeg_io.outbuf = static_cast<uint8_t*>(image_data);

    ret = jpeg_dec_process(jpeg_dec, &jpeg_io);
    if (ret != JPEG_ERR_OK) {
        ESP_LOGE(TAG, "Failed to decode JPEG: %d", ret);
        if (!from_ring_buffer) {
            jpeg_free_align(image_data);
        } else {
            ReleaseRingBuffer(image_data);
        }
        return nullptr;
    }

    ESP_LOGD(TAG, "JPEG decoded: %dx%d RGB565 (%s, seq=%u)", out_info.width, out_info.height,
             from_ring_buffer ? "ring-buffer" : "direct-alloc", sequence_id);

    try {
        std::unique_ptr<LvglImage> lvgl_image;

        if (from_ring_buffer) {
            lvgl_image = std::make_unique<LvglBorrowedImage>(
                image_data, rgb_size, out_info.width, out_info.height,
                out_info.width * 2,  // stride = width * 2 bytes per pixel
                LV_COLOR_FORMAT_RGB565);
        } else {
            lvgl_image = std::make_unique<LvglAllocatedImage>(image_data, rgb_size, out_info.width,
                                                              out_info.height,
                                                              out_info.width * 2,  // stride
                                                              LV_COLOR_FORMAT_RGB565);
        }

        return lvgl_image;
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "Failed to create LvglImage: %s", e.what());
        if (!from_ring_buffer) {
            jpeg_free_align(image_data);
        } else {
            ReleaseRingBuffer(image_data);
        }
        return nullptr;
    }
}

void ImageService::SetCallbacks(ImageServiceCallbacks& callbacks) { callbacks_ = callbacks; }

bool ImageService::IsIdle() {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    return receive_queue_.empty() && assembly_map_.empty() && decode_queue_.empty() &&
           display_queue_.empty();
}

void ImageService::ClearQueues() {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    receive_queue_.clear();
    assembly_map_.clear();
    decode_queue_.clear();
    display_queue_.clear();
    queue_cv_.notify_all();

    ESP_LOGI(TAG, "All queues cleared");
}

void ImageService::ResetStatistics() {
    statistics_.received_packets = 0;
    statistics_.assembled_images = 0;
    statistics_.decoded_images = 0;
    statistics_.displayed_images = 0;
    statistics_.dropped_packets = 0;
    statistics_.decode_errors = 0;
    statistics_.timeout_assemblies = 0;

    ESP_LOGI(TAG, "Statistics reset");
}
