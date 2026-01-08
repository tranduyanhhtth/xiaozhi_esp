#ifndef IMAGE_SERVICE_H
#define IMAGE_SERVICE_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>

#include "protocols/protocol.h"

class LvglImage;

#define MAX_RECEIVE_PACKETS_IN_QUEUE 10
#define MAX_DECODE_IMAGES_IN_QUEUE 3
#define MAX_DISPLAY_IMAGES_IN_QUEUE 2
#define IMAGE_ASSEMBLY_TIMEOUT_MS 5000
#define IMAGE_CLEANUP_INTERVAL_MS 2000
#define RING_BUFFER_POOL_SIZE 3

#define IS_EVENT_RECEIVE_NOT_EMPTY (1 << 0)
#define IS_EVENT_DECODE_NOT_EMPTY (1 << 1)
#define IS_EVENT_SERVICE_STOPPED (1 << 2)

struct RingBufferSlot {
    void* data = nullptr;
    size_t capacity = 0;
    std::atomic<bool> in_use{false};
    uint32_t sequence_id = 0;
};

struct ImageStreamTask {
    uint32_t sequence_id;
    uint32_t total_packets;
    uint32_t packet_index;
    std::vector<uint8_t> payload;
    std::chrono::steady_clock::time_point received_time;
};

struct ImageAssembly {
    uint32_t sequence_id;
    uint32_t total_packets;
    uint32_t received_packets;
    std::vector<uint8_t> assembled_data;
    std::chrono::steady_clock::time_point first_packet_time;
    std::map<uint32_t, bool> packet_map;

    bool IsComplete() const { return received_packets == total_packets; }
    bool IsTimeout(std::chrono::milliseconds timeout) const {
        auto now = std::chrono::steady_clock::now();
        auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - first_packet_time);
        return elapsed > timeout;
    }
};

struct DecodedImage {
    std::unique_ptr<LvglImage> image;
    uint32_t sequence_id;
    size_t data_size;
};

struct ImageServiceCallbacks {
    std::function<void()> on_image_ready;
    std::function<void(const std::string&)> on_decode_error;
};

struct ImageDebugStats {
    std::atomic<uint32_t> received_packets{0};
    std::atomic<uint32_t> assembled_images{0};
    std::atomic<uint32_t> decoded_images{0};
    std::atomic<uint32_t> displayed_images{0};
    std::atomic<uint32_t> dropped_packets{0};
    std::atomic<uint32_t> decode_errors{0};
    std::atomic<uint32_t> timeout_assemblies{0};
};

class ImageService {
public:
    ImageService();
    ~ImageService();

    void Initialize();
    void Start();
    void Stop();

    bool PushPacketToReceiveQueue(std::unique_ptr<ImageStreamPacket> packet);

    std::unique_ptr<DecodedImage> PopDecodedImage();

    void SetCallbacks(ImageServiceCallbacks& callbacks);
    bool IsIdle();
    void ClearQueues();

    const ImageDebugStats& GetStatistics() const { return statistics_; }
    void ResetStatistics();

private:
    EventGroupHandle_t event_group_;

    TaskHandle_t receive_task_handle_ = nullptr;
    TaskHandle_t decode_task_handle_ = nullptr;

    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;

    std::deque<std::unique_ptr<ImageStreamTask>> receive_queue_;
    std::map<uint32_t, std::unique_ptr<ImageAssembly>> assembly_map_;
    std::deque<std::unique_ptr<ImageAssembly>> decode_queue_;
    std::deque<std::unique_ptr<DecodedImage>> display_queue_;

    ImageServiceCallbacks callbacks_;
    ImageDebugStats statistics_;
    bool service_stopped_ = true;
    uint32_t last_sequence_id_ = 0;

    std::chrono::steady_clock::time_point last_cleanup_time_;

    void ReceiveTask();
    void DecodeTask();

    void CleanupStaleAssemblies();
    std::unique_ptr<LvglImage> DecodeJpeg(const std::vector<uint8_t>& data, uint32_t sequence_id);
    bool ProcessImagePacket(std::unique_ptr<ImageStreamTask> task);

    void* jpeg_dec_handle_ = nullptr;
    std::mutex decoder_mutex_;

    RingBufferSlot ring_buffers_[RING_BUFFER_POOL_SIZE];

    void InitializeDecoder();
    void CleanupDecoder();
    RingBufferSlot* AcquireRingBuffer(size_t required_size, uint32_t sequence_id);
    void ReleaseRingBuffer(void* buffer_data);
};

#endif  // IMAGE_SERVICE_H
