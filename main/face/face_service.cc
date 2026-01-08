#include "face_service.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <inttypes.h>
#include <linux/videodev2.h>
#include <algorithm>
#include <string>

#include "board.h"
#include "display.h"
#include "face_snapshot_store.h"
#include "human_face_detect.hpp"
#if CONFIG_ENABLE_FACE_RECOGNITION
#include "human_face_recognition.hpp"
#endif

namespace {
constexpr char TAG[] = "FaceService";
}

FaceService::FaceService() { ESP_LOGD(TAG, "FaceService constructor"); }

FaceService::~FaceService() {
    if (initialized_.load()) {
        ESP_LOGW(TAG, "FaceService destroyed without explicit Stop() call - forcing cleanup");
        Stop();
    }
}

void FaceService::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!initialized_.load()) {
        ESP_LOGI(TAG, "Face service not initialized, skipping shutdown");
        return;
    }

    ESP_LOGI(TAG, "Shutting down face service...");

    enabled_.store(false);

    if (processing_task_) {
        vTaskDelete(processing_task_);
        processing_task_ = nullptr;
        ESP_LOGD(TAG, "Processing task deleted");
    }

    if (frame_queue_) {
        dl::image::img_t img;
        int flushed = 0;
        while (xQueueReceive(frame_queue_, &img, 0) == pdPASS) {
            if (img.data) {
                heap_caps_free(img.data);
                flushed++;
            }
        }
        vQueueDelete(frame_queue_);
        frame_queue_ = nullptr;
        if (flushed > 0) {
            ESP_LOGD(TAG, "Flushed %d queued frames on shutdown", flushed);
        }
    }

#if CONFIG_ENABLE_FACE_RECOGNITION
    if (recognizer_) {
        ESP_LOGI(TAG, "Face database: %d enrolled faces", recognizer_->get_num_feats());
    }
#endif

    initialized_.store(false);
    ESP_LOGI(TAG, "Face service shutdown complete");
}

esp_err_t FaceService::Initialize(const char* db_path) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (initialized_.load()) {
        ESP_LOGW(TAG, "Face service already initialized, skipping");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Initializing face service...");

    if (!detector_) {
        try {
            ESP_LOGI(TAG, "Loading face detection models from firmware...");
            detector_ = std::make_unique<HumanFaceDetect>();
            ESP_LOGI(TAG, "✓ Face detector initialized successfully");
        } catch (const std::exception& e) {
            ESP_LOGE(TAG, "✗ Failed to initialize face detector: %s", e.what());
            ESP_LOGE(TAG, "  Make sure face detection models are embedded in firmware");
            return ESP_FAIL;
        } catch (...) {
            ESP_LOGE(TAG, "✗ Failed to initialize face detector (unknown error)");
            return ESP_FAIL;
        }
    }

#if CONFIG_ENABLE_FACE_RECOGNITION
    if (!recognizer_ && db_path) {
        db_path_ = db_path;
        try {
            ESP_LOGI(TAG, "Loading face recognition model from firmware...");
            recognizer_ =
                std::make_unique<HumanFaceRecognizer>(const_cast<char*>(db_path_.c_str()));
            ESP_LOGI(TAG, "✓ Face recognizer initialized (database: %s)", db_path_.c_str());
            ESP_LOGI(TAG, "  Enrolled faces: %d", recognizer_->get_num_feats());
        } catch (const std::exception& e) {
            ESP_LOGE(TAG, "✗ Failed to initialize face recognizer: %s", e.what());
            ESP_LOGE(TAG, "  Make sure face recognition models are embedded in firmware");
            return ESP_FAIL;
        } catch (...) {
            ESP_LOGE(TAG, "✗ Failed to initialize face recognizer (unknown error)");
            return ESP_FAIL;
        }
    }
#endif

    if (!detector_) {
        ESP_LOGE(TAG, "Face detector is not initialized");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Face service initialization complete");

#if CONFIG_ENABLE_FACE_EMOTION
    // TEMPORARILY DISABLED: FER model has compatibility issues with esp-dl Conv layer
    // The model structure from vicksam/fer-model (TF -> TFLite -> .espdl) is not fully compatible
    // TODO: Re-convert model with proper esp-dl compatible structure or use official espressif FER
    // model
    ESP_LOGW(TAG, "FER model temporarily disabled due to Conv layer compatibility issues");
    // if (!emotion_recognizer_) {
    //     try {
    //         ESP_LOGI(TAG, "Loading Face Emotion Recognition model (free heap: %u)...",
    //                  esp_get_free_heap_size());
    //         emotion_recognizer_ =
    //             std::make_unique<face_emotion::Emotion>("ferplus_model_pd_best.espdl");
    //         ESP_LOGI(TAG, "✓ Face Emotion Recognizer initialized successfully (free heap: %u)",
    //                  esp_get_free_heap_size());
    //     } catch (const std::exception& e) {
    //         ESP_LOGE(TAG, "✗ Failed to initialize Face Emotion Recognizer: %s", e.what());
    //         return ESP_FAIL;
    //     } catch (...) {
    //         ESP_LOGE(TAG, "✗ Failed to initialize Face Emotion Recognizer (unknown error)");
    //         return ESP_FAIL;
    //     }
    // } else {
    //     ESP_LOGI(TAG, "Face Emotion Recognizer already initialized");
    // }
#else
    ESP_LOGW(TAG, "CONFIG_ENABLE_FACE_EMOTION is not enabled in sdkconfig");
#endif

    if (!frame_queue_) {
        frame_queue_ = xQueueCreate(kFrameQueueSize, sizeof(dl::image::img_t));
        if (!frame_queue_) {
            ESP_LOGE(TAG, "Failed to create frame queue");
            return ESP_FAIL;
        }
        ESP_LOGI(TAG, "Frame queue created (size: %d)", kFrameQueueSize);
    }

    if (!processing_task_) {
        BaseType_t ret = xTaskCreate(ProcessingTask, "face_proc", kProcessingTaskStack, this,
                                     kProcessingTaskPriority, &processing_task_);
        if (ret != pdPASS) {
            ESP_LOGE(TAG, "Failed to create processing task");
            return ESP_FAIL;
        }
        ESP_LOGI(TAG, "Face processing task created (stack: %dKB, priority: %d)",
                 kProcessingTaskStack / 1024, kProcessingTaskPriority);
    }

    initialized_.store(true);
    ESP_LOGI(TAG, "Face service initialization complete");

    return ESP_OK;
}

void FaceService::Enable(bool enable) {
    bool was_enabled = enabled_.exchange(enable);

    if (was_enabled && !enable && frame_queue_) {
        dl::image::img_t img;
        int flushed = 0;
        while (xQueueReceive(frame_queue_, &img, 0) == pdPASS) {
            if (img.data) {
                heap_caps_free(img.data);
                flushed++;
            }
        }
        if (flushed > 0) {
            ESP_LOGD(TAG, "Flushed %d queued frames on disable", flushed);
        }
    }

    ESP_LOGD(TAG, "Face processing %s", enable ? "enabled" : "disabled");
}

bool FaceService::QueueFrame(dl::image::img_t img) {
    if (!enabled_.load() || !frame_queue_) {
        ESP_LOGD(TAG, "QueueFrame: Service disabled or not initialized (enabled=%d, queue=%p)",
                 enabled_.load(), frame_queue_);
        if (img.data) {
            heap_caps_free(img.data);
        }
        return false;
    }

    if (xQueueSend(frame_queue_, &img, 0) != pdPASS) {
        frames_dropped_.fetch_add(1, std::memory_order_relaxed);
        ESP_LOGD(TAG, "Frame queue full, dropping frame (total dropped: %llu)",
                 frames_dropped_.load());
        heap_caps_free(img.data);
        return false;
    }

    uint64_t queued = frames_queued_.fetch_add(1, std::memory_order_relaxed) + 1;
    ESP_LOGD(TAG, "Frame queued successfully (total: %" PRIu64 ", size: %ux%u, type: %d)", queued,
             (unsigned)img.width, (unsigned)img.height, (int)img.pix_type);
    return true;
}

void FaceService::ProcessingTask(void* arg) {
    FaceService* service = static_cast<FaceService*>(arg);
    service->ProcessingLoop();
}

void FaceService::ProcessingLoop() {
    ESP_LOGI(TAG, "Face processing task started");

    dl::image::img_t img;
    uint32_t loop_count = 0;

    while (true) {
        if (xQueueReceive(frame_queue_, &img, pdMS_TO_TICKS(100)) == pdPASS) {
            ESP_LOGD(TAG, "Processing frame %lu (size: %ux%u, enabled: %d)",
                     (unsigned long)loop_count, (unsigned)img.width, (unsigned)img.height,
                     enabled_.load());

            if (enabled_.load()) {
                ProcessFrame(img);
                frames_processed_.fetch_add(1, std::memory_order_relaxed);
                // Allow idle task to run and feed the watchdog after heavy processing
                vTaskDelay(pdMS_TO_TICKS(1));
            }

            if (img.data) {
                heap_caps_free(img.data);
                img.data = nullptr;
            }
        }

        if (++loop_count % 100 == 0) {
            UBaseType_t high_water_mark = uxTaskGetStackHighWaterMark(nullptr);
            if (high_water_mark < 1024) {  // Less than 1KB free
                ESP_LOGW(TAG, "Low stack space: %u bytes remaining", high_water_mark);
            } else {
                ESP_LOGD(TAG, "Stack usage: %u bytes free of %u", high_water_mark,
                         kProcessingTaskStack);
            }
        }

        // Yield to prevent watchdog triggers when no frame was processed in this iteration
        if (!enabled_.load()) {
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
}

void FaceService::ProcessFrame(const dl::image::img_t& img) {
    ESP_LOGD(TAG, "ProcessFrame called (enabled: %d, detector: %p, img: %ux%u type:%d)",
             enabled_.load(), detector_.get(), (unsigned)img.width, (unsigned)img.height,
             (int)img.pix_type);

    if (!enabled_.load() || !detector_) {
        return;
    }

    auto result = std::make_shared<DetectionResult>();
    result->frame_width = img.width;
    result->frame_height = img.height;
    result->faces.clear();
    result->recognized_id = -1;
    result->similarity = 0.0f;

    try {
        uint32_t first_pixels = 0;
        if (img.data) {
            uint8_t* data_bytes = static_cast<uint8_t*>(img.data);
            first_pixels = (data_bytes[0] << 24) | (data_bytes[1] << 16) | (data_bytes[2] << 8) |
                           data_bytes[3];
        }
        ESP_LOGD(
            TAG,
            "Running face detection on frame %ux%u (data=%p, type=%d, first_4_bytes=0x%08lX)...",
            (unsigned)img.width, (unsigned)img.height, img.data, (int)img.pix_type, first_pixels);
        auto& detect_results = detector_->run(img);

        ESP_LOGI(TAG, "Face detection complete: %u faces detected", detect_results.size());

        // Workaround for duplicate detection issue: if too many faces detected (likely duplicates),
        // keep only the one with highest confidence score
        std::list<dl::detect::result_t> filtered_results;
        if (detect_results.size() > 3) {
            ESP_LOGW(TAG,
                     "Too many faces detected (%u), likely duplicates - keeping only highest score",
                     detect_results.size());
            auto best =
                std::max_element(detect_results.begin(), detect_results.end(),
                                 [](const dl::detect::result_t& a, const dl::detect::result_t& b) {
                                     return a.score < b.score;
                                 });
            if (best != detect_results.end()) {
                filtered_results.push_back(*best);
            }
        } else {
            filtered_results = detect_results;
        }

        result->faces.reserve(filtered_results.size());
        ESP_LOGI(TAG, "After filtering: %u faces", filtered_results.size());

        if (filtered_results.empty()) {
            // No faces detected
            latest_result_.store(result, std::memory_order_release);
            return;
        }

        int idx = 0;
        for (const auto& det : filtered_results) {
            if (det.box.size() < 4) {
                continue;
            }

            ESP_LOGD(TAG, "Face[%d]: box=(%d,%d)-(%d,%d) score=%.3f", idx++, det.box[0], det.box[1],
                     det.box[2], det.box[3], det.score);

            DetectionResult::Face face;
            face.left = det.box[0];
            face.top = det.box[1];
            face.right = det.box[2];
            face.bottom = det.box[3];
            face.score = det.score;

#if CONFIG_ENABLE_FACE_EMOTION
            if (emotion_recognizer_) {
                ESP_LOGD(TAG, "Running emotion recognition on face[%d]...", idx - 1);
                try {
                    auto emotion_res = emotion_recognizer_->predict(img, det.box);

                    face.emotion_label = emotion_res.first;
                    face.emotion_score = emotion_res.second;
                    ESP_LOGI(TAG, "  Face[%d] Emotion: %s (%.2f%%)", idx - 1,
                             face.emotion_label.c_str(), face.emotion_score * 100.0f);
                    face.label = face.emotion_label + " (" +
                                 std::to_string((int)(face.emotion_score * 100)) + "%)";
                } catch (const std::exception& e) {
                    ESP_LOGE(TAG, "  Failed to predict emotion: %s", e.what());
                } catch (...) {
                    ESP_LOGE(TAG, "  Failed to predict emotion (unknown error)");
                }
            } else {
                ESP_LOGW(TAG, "Emotion recognizer not initialized, skipping emotion detection");
            }
#else
            ESP_LOGD(TAG, "CONFIG_ENABLE_FACE_EMOTION not enabled, skipping emotion detection");
#endif

            result->faces.push_back(std::move(face));
        }

        result->detection_count = result->faces.size();
        result->face_detected = result->detection_count > 0;

        if (!result->face_detected) {
            latest_result_.store(result, std::memory_order_release);
            return;
        }

#if CONFIG_ENABLE_FACE_RECOGNITION
        if (recognizer_) {
            if (enroll_requested_.exchange(false)) {
                HandleEnrollment(img, filtered_results);
            } else {
                auto recognition = recognizer_->recognize(img, filtered_results);
                if (!recognition.empty()) {
                    auto& snapshot_store = FaceSnapshotStore::GetInstance();
                    for (size_t i = 0; i < recognition.size() && i < result->faces.size(); ++i) {
                        result->faces[i].recognized_id = recognition[i].id;
                        result->faces[i].similarity = recognition[i].similarity;
                        if (recognition[i].similarity > 0.0f) {
                            result->faces[i].label = snapshot_store.GetLabel(recognition[i].id);
                        }
                        if (result->faces[i].label.empty() && recognition[i].similarity > 0.0f) {
                            result->faces[i].label = "ID " + std::to_string(recognition[i].id);
                        }
                        result->similarity =
                            std::max(result->similarity, recognition[i].similarity);
                    }

                    result->recognized_id = recognition.front().id;

                    ESP_LOGI(TAG, "Recognized face ID=%d similarity=%.3f", result->recognized_id,
                             result->similarity * 100.0f);
                }
            }
        }
#endif

    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "Exception during face processing: %s", e.what());
        result = std::make_shared<DetectionResult>();
    } catch (...) {
        ESP_LOGE(TAG, "Unknown exception during face processing");
        result = std::make_shared<DetectionResult>();
    }

    latest_result_.store(result, std::memory_order_release);

    if (callback_) {
        try {
            callback_(*result);
        } catch (const std::exception& e) {
            ESP_LOGE(TAG, "Exception in user callback: %s", e.what());
        } catch (...) {
            ESP_LOGE(TAG, "Unknown exception in user callback");
        }
    }
}

#if CONFIG_ENABLE_FACE_RECOGNITION
void FaceService::HandleEnrollment(const dl::image::img_t& img,
                                   const std::list<dl::detect::result_t>& detect_results) {
    if (!recognizer_) {
        ESP_LOGW(TAG, "Enrollment requested but recognizer not initialized");
        return;
    }

    esp_err_t err = recognizer_->enroll(img, detect_results);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Enrollment failed: %s", esp_err_to_name(err));
        if (auto display = Board::GetInstance().GetDisplay()) {
            display->ShowNotification("Enrollment failed", 3000);
        }
        return;
    }

    int new_face_id = recognizer_->get_num_feats() - 1;
    ESP_LOGI(TAG, "Enrollment success! Total faces: %d, New ID: %d", recognizer_->get_num_feats(),
             new_face_id);

    auto& snapshot_store = FaceSnapshotStore::GetInstance();
    size_t bytes_per_pixel;
    uint32_t v4l2_format;

    switch (img.pix_type) {
        case dl::image::DL_IMAGE_PIX_TYPE_RGB565:
            bytes_per_pixel = 2;
            v4l2_format = V4L2_PIX_FMT_RGB565;
            break;
        case dl::image::DL_IMAGE_PIX_TYPE_RGB888:
            bytes_per_pixel = 3;
            v4l2_format = V4L2_PIX_FMT_RGB24;
            break;
        default:
            ESP_LOGW(TAG, "Unsupported pixel format %d for snapshot, skipping", img.pix_type);
            bytes_per_pixel = 0;
            v4l2_format = 0;
            break;
    }

    if (bytes_per_pixel > 0) {
        size_t buffer_size = img.width * img.height * bytes_per_pixel;
        err = snapshot_store.SaveSnapshot(static_cast<const uint8_t*>(img.data), buffer_size,
                                          img.width, img.height, v4l2_format, new_face_id);
        if (err == ESP_OK) {
            ESP_LOGD(TAG, "Face snapshot saved for ID: %d (format: 0x%x, size: %u bytes)",
                     new_face_id, v4l2_format, buffer_size);
        } else {
            ESP_LOGW(TAG, "Failed to save face snapshot: %s", esp_err_to_name(err));
        }
    }

    // Show success notification
    std::string label = snapshot_store.GetLabel(new_face_id);
    if (auto display = Board::GetInstance().GetDisplay()) {
        char message[96];
        snprintf(message, sizeof(message), "Enrolled: %s", label.c_str());
        display->ShowNotification(message, 4000);
    }
}
#endif

esp_err_t FaceService::EnrollNextFace() {
#if CONFIG_ENABLE_FACE_RECOGNITION
    if (!recognizer_) {
        ESP_LOGW(TAG, "Enrollment requested but recognizer not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    int current_count = recognizer_->get_num_feats();
    if (current_count >= kMaxEnrolledFaces) {
        ESP_LOGW(TAG, "Face enrollment limit reached (%d/%d)", current_count, kMaxEnrolledFaces);
        if (auto display = Board::GetInstance().GetDisplay()) {
            char message[64];
            snprintf(message, sizeof(message), "Limit reached: %d faces max", kMaxEnrolledFaces);
            display->ShowNotification(message, 3000);
        }
        return ESP_ERR_NO_MEM;
    }

    enroll_requested_.store(true);
    enroll_request_time_.store(esp_timer_get_time(), std::memory_order_release);
    ESP_LOGI(TAG, "Enrollment requested - will enroll next detected face (%d/%d)", current_count,
             kMaxEnrolledFaces);

    if (auto display = Board::GetInstance().GetDisplay()) {
        display->ShowNotification("Position face in frame to enroll", 3000);
    }

    return ESP_OK;
#else
    ESP_LOGW(TAG, "Enrollment requested but recognition is disabled");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

#if CONFIG_ENABLE_FACE_RECOGNITION
int FaceService::GetEnrolledCount() const { return recognizer_ ? recognizer_->get_num_feats() : 0; }
#endif

esp_err_t FaceService::ClearDatabase() {
#if CONFIG_ENABLE_FACE_RECOGNITION
    if (!recognizer_) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = recognizer_->clear_all_feats();
    if (err == ESP_OK) {
        ESP_LOGD(TAG, "Face database cleared");
        if (auto display = Board::GetInstance().GetDisplay()) {
            display->ShowNotification("All faces deleted", 2000);
        }
    } else {
        ESP_LOGE(TAG, "Failed to clear database: %s", esp_err_to_name(err));
    }
    return err;
#else
    ESP_LOGW(TAG, "Clear database requested but recognition is disabled");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}
