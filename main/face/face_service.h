#ifndef CHATBOT_ESP32_FACE_FACE_SERVICE_H_
#define CHATBOT_ESP32_FACE_FACE_SERVICE_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <esp_err.h>

#include "dl_detect_define.hpp"
#include "dl_image_define.hpp"
#include "sdkconfig.h"

#if CONFIG_ENABLE_FACE_EMOTION
#include "face_emotion_recognition.hpp"
#endif

class HumanFaceDetect;
#if CONFIG_ENABLE_FACE_RECOGNITION
class HumanFaceRecognizer;
#endif

class FaceService {
public:
    struct DetectionResult {
        struct Face {
            int left = 0;
            int top = 0;
            int right = 0;
            int bottom = 0;
            float score = 0.0f;
            int recognized_id = -1;
            float similarity = 0.0f;
            std::string label;
            std::string emotion_label;
            float emotion_score = 0.0f;
        };

        bool face_detected = false;
        size_t detection_count = 0;
        int recognized_id = -1;
        uint16_t frame_width = 0;
        uint16_t frame_height = 0;
        std::vector<Face> faces;
        float similarity = 0.0f;  // Best similarity among recognized faces
    };

    struct PerformanceStats {
        uint64_t frames_queued = 0;
        uint64_t frames_dropped = 0;
        uint64_t frames_processed = 0;
        float drop_rate = 0.0f;  // Percentage of dropped frames
    };

    using DetectionCallback = std::function<void(const DetectionResult&)>;

    FaceService();
    ~FaceService();

    FaceService(const FaceService&) = delete;
    FaceService& operator=(const FaceService&) = delete;

    void Stop();

    esp_err_t Initialize(const char* db_path = "/face_data/face.db");

    void Enable(bool enable);
    bool IsEnabled() const { return enabled_.load(); }

    /**
     * @brief Queue a frame for async face detection/recognition
     *
     * This method takes ownership of the frame data. The caller must allocate
     * frame data that can be freed by the face service after processing.
     *
     * @param img Frame data - face service takes ownership and will free img.data
     * @return true if frame was queued, false if queue is full (frame dropped)
     */
    bool QueueFrame(dl::image::img_t img);

    /**
     * @brief Register callback for face detection events
     * @param callback Function to call when faces are detected
     */
    void RegisterCallback(DetectionCallback callback) {
        std::lock_guard<std::mutex> lock(mutex_);
        callback_ = std::move(callback);
    }

    /**
     * @brief Request enrollment of the next detected face
     * @return ESP_OK if request accepted
     */
    esp_err_t EnrollNextFace();

    /**
     * @brief Clear all enrolled faces from database
     * @return ESP_OK on success
     */
    esp_err_t ClearDatabase();

    /**
     * @brief Get the last detection result (lock-free read)
     */
    DetectionResult GetLatestResult() const {
        return *latest_result_.load(std::memory_order_acquire);
    }

    PerformanceStats GetStats() const {
        PerformanceStats stats;
        stats.frames_queued = frames_queued_.load(std::memory_order_relaxed);
        stats.frames_dropped = frames_dropped_.load(std::memory_order_relaxed);
        stats.frames_processed = frames_processed_.load(std::memory_order_relaxed);
        if (stats.frames_queued > 0) {
            stats.drop_rate = (stats.frames_dropped * 100.0f) / stats.frames_queued;
        }
        return stats;
    }

#if CONFIG_ENABLE_FACE_RECOGNITION
    int GetEnrolledCount() const;
#endif

private:
    // Background processing task
    static void ProcessingTask(void* arg);
    void ProcessingLoop();
    void ProcessFrame(const dl::image::img_t& img);

#if CONFIG_ENABLE_FACE_RECOGNITION
    void HandleEnrollment(const dl::image::img_t& img,
                          const std::list<dl::detect::result_t>& detect_results);
#endif

    std::mutex mutex_;
    std::unique_ptr<HumanFaceDetect> detector_;
#if CONFIG_ENABLE_FACE_EMOTION
    std::unique_ptr<face_emotion::Emotion> emotion_recognizer_;
#endif
#if CONFIG_ENABLE_FACE_RECOGNITION
    std::unique_ptr<HumanFaceRecognizer> recognizer_;
    std::string db_path_;
#endif

    std::atomic<bool> initialized_{false};
    std::atomic<bool> enabled_{false};
    std::atomic<bool> enroll_requested_{false};
    std::atomic<int64_t> enroll_request_time_{0};  // Timestamp when enrollment was requested
    static constexpr int64_t kEnrollmentTimeoutUs = 30 * 1000000;  // 30 seconds in microseconds

    TaskHandle_t processing_task_{nullptr};
    QueueHandle_t frame_queue_{nullptr};
    static constexpr size_t kFrameQueueSize = 5;
    static constexpr size_t kProcessingTaskStack = 8 * 1024;
    static constexpr UBaseType_t kProcessingTaskPriority = 3;
    static constexpr int kMaxEnrolledFaces = 3;

    std::atomic<uint64_t> frames_queued_{0};
    std::atomic<uint64_t> frames_dropped_{0};
    std::atomic<uint64_t> frames_processed_{0};

    DetectionCallback callback_;
    std::atomic<std::shared_ptr<DetectionResult>> latest_result_{
        std::make_shared<DetectionResult>()};
};

#endif  // CHATBOT_ESP32_FACE_FACE_SERVICE_H_
