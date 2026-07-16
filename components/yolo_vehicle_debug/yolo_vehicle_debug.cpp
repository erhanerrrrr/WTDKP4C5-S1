#include "yolo_vehicle_debug.hpp"

#include <inttypes.h>
#include <exception>
#include <list>
#include <new>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "dl_image_define.hpp"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pedestrian_detect.hpp"
#include "runtime_gate.h"
#include "runtime_metrics.h"
#include "speech_player.h"
#include "speech_semantics.h"

static const char *TAG = "pico_detect";

static constexpr float YOLO_VEHICLE_MIN_CONFIDENCE = 0.70f;
static constexpr float YOLO_VEHICLE_NMS_THRESHOLD = 0.70f;
static constexpr float YOLO_VEHICLE_MAX_BOX_AREA_RATIO = 0.70f;
static constexpr int64_t YOLO_VEHICLE_IDLE_LOG_INTERVAL_US = 10 * 1000 * 1000;
static constexpr int64_t YOLO_VEHICLE_HIT_LOG_INTERVAL_US = 2 * 1000 * 1000;
static constexpr int64_t YOLO_VEHICLE_CN_ALERT_INTERVAL_US = 300 * 1000;
static constexpr int64_t YOLO_VEHICLE_ACCEPT_INTERVAL_US = 200 * 1000;
static constexpr int64_t YOLO_VEHICLE_PRESSURE_LOG_INTERVAL_US = 5 * 1000 * 1000;
static constexpr uint32_t YOLO_VEHICLE_POST_INFER_YIELD_MS = 1;
static constexpr uint32_t YOLO_VEHICLE_OBSERVATION_TTL_MS = 2000;
static constexpr uint32_t YOLO_VEHICLE_RECOVERY_INITIAL_MS = 250;
static constexpr uint32_t YOLO_VEHICLE_RECOVERY_MAX_MS = 8000;
static constexpr size_t RGB565_BYTES_PER_PIXEL = 2;
static constexpr uint32_t YOLO_VEHICLE_TASK_STACK_BYTES = 16 * 1024;
static constexpr UBaseType_t YOLO_VEHICLE_TASK_PRIORITY = 4;

static PedestrianDetect *s_detector = nullptr;
static bool s_first_run = true;
static bool s_warmup_prepared = false;
static bool s_warmup_done = false;
static bool s_ready_prompt_emitted = false;
static bool s_short_frame_warned = false;
static int64_t s_next_idle_log_us = 0;
static int64_t s_next_hit_log_us = 0;
static int64_t s_next_cn_alert_us = 0;
static int64_t s_next_accept_us = 0;
static int64_t s_next_pressure_log_us = 0;

static SemaphoreHandle_t s_frame_lock = nullptr;
static TaskHandle_t s_task_handle = nullptr;
static uint8_t *s_frame_buffer = nullptr;
static size_t s_frame_bytes = 0;
static uint16_t s_frame_width = 0;
static uint16_t s_frame_height = 0;
static bool s_frame_ready = false;
static bool s_inference_active = false;
static uint32_t s_ready_frame_id = 0;
static int64_t s_ready_submit_us = 0;
static int64_t s_ready_frame_timestamp_us = 0;
static uint32_t s_overwritten_pending_frames = 0;
static uint32_t s_dropped_busy_frames = 0;
static bool s_worker_started_log = false;

static void mark_inference_idle(void)
{
    if (xSemaphoreTake(s_frame_lock, portMAX_DELAY) == pdTRUE) {
        s_inference_active = false;
        xSemaphoreGive(s_frame_lock);
    }
}

static void publish_vision_status(speech_observation_health_t health, int64_t timestamp_us)
{
    speech_vision_observation_t vision = {};
    vision.timestamp_us = timestamp_us > 0 ? timestamp_us : esp_timer_get_time();
    vision.health = health;
    speech_semantics_submit_vision(&vision);
}

static void release_detector(void)
{
    PedestrianDetect *detector = s_detector;
    s_detector = nullptr;
    delete detector;
}

static void log_yolo_pressure(const char *stage)
{
    ESP_LOGI(TAG,
             "[YOLO][PRESSURE] %s: SRAM free=%u KB largest=%u KB, PSRAM free=%u KB largest=%u KB",
             stage ? stage : "unknown",
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
}

static void emit_yolo_ready_prompt(void)
{
    speech_player_emit_event(
        "tts_request",
        "{\"text\":\"\\u89c6\\u89c9\\u8bc6\\u522b\\u5df2\\u5c31\\u7eea\\u3002\","
        "\"source\":\"yolo_vehicle\",\"route\":\"cloud_tts\",\"priority\":\"normal\","
        "\"key\":\"yolo_ready\"}");
}

static void finish_yolo_warmup(bool ready)
{
    if (!s_warmup_done) {
        s_warmup_done = true;
        runtime_gate_set_yolo_warmup_active(false);
        runtime_gate_set_yolo_warmup_done();
    }
    if (ready && !s_ready_prompt_emitted) {
        s_ready_prompt_emitted = true;
        emit_yolo_ready_prompt();
    }
}

static bool is_vehicle_category(int category)
{
    (void)category;
    return true;
}

static const char *vehicle_category_name(int category)
{
    (void)category;
    return "pedestrian";
}

static const char *vehicle_category_name_zh(int category)
{
    (void)category;
    return "行人";
}

static const char *coco_category_name(int category)
{
    return vehicle_category_name(category);
}

static int box_direction_index(const std::vector<int> &box, uint16_t width)
{
    if (box.size() < 4 || width == 0) {
        return -1;
    }

    const int center_x = (box[0] + box[2]) / 2;
    const int center_min = width / 4;
    const int center_max = (width * 3) / 4;
    if (center_x < center_min) {
        return 0;
    }
    if (center_x > center_max) {
        return 2;
    }
    return 1;
}

static bool is_oversized_detection(const dl::detect::result_t &result, uint16_t width, uint16_t height)
{
    if (width == 0 || height == 0) {
        return false;
    }
    const int frame_area = (int)width * (int)height;
    return frame_area > 0 &&
           result.box_area() > (int)(frame_area * YOLO_VEHICLE_MAX_BOX_AREA_RATIO);
}

static const char *box_direction_name_zh(int direction)
{
    switch (direction) {
    case 0:
        return "左前方";
    case 1:
        return "前方";
    case 2:
        return "右前方";
    default:
        return "前方";
    }
}

static const char *box_direction(const std::vector<int> &box, uint16_t width)
{
    int direction = box_direction_index(box, width);
    if (direction < 0) {
        return "unknown";
    }

    if (direction == 0) {
        return "front-left";
    }
    if (direction == 2) {
        return "front-right";
    }
    return "front";
}

static esp_err_t ensure_frame_storage(uint16_t width, uint16_t height)
{
    if (width == 0 || height == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t expected_bytes = static_cast<size_t>(width) * height * RGB565_BYTES_PER_PIXEL;
    if (s_frame_buffer != nullptr) {
        if (s_frame_width == width && s_frame_height == height && s_frame_bytes == expected_bytes) {
            return ESP_OK;
        }
        ESP_LOGE(TAG, "[YOLO] frame size changed after start: current=%ux%u new=%ux%u",
                 s_frame_width,
                 s_frame_height,
                 width,
                 height);
        return ESP_ERR_INVALID_STATE;
    }

    if (s_frame_lock == nullptr) {
        s_frame_lock = xSemaphoreCreateMutex();
        if (s_frame_lock == nullptr) {
            ESP_LOGE(TAG, "[YOLO] failed to create frame mutex");
            return ESP_ERR_NO_MEM;
        }
    }

    s_frame_buffer = static_cast<uint8_t *>(
        heap_caps_aligned_alloc(16, expected_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (s_frame_buffer == nullptr) {
        ESP_LOGE(TAG, "[YOLO] failed to allocate bounded frame buffer: %u bytes",
                 static_cast<unsigned>(expected_bytes));
        return ESP_ERR_NO_MEM;
    }

    s_frame_width = width;
    s_frame_height = height;
    s_frame_bytes = expected_bytes;
    ESP_LOGI(TAG,
             "[YOLO] bounded frame buffer ready: %ux%u bytes=%u x1 free_spiram=%u",
             width,
             height,
             static_cast<unsigned>(expected_bytes),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    return ESP_OK;
}

static void print_chinese_vehicle_alerts(const std::list<dl::detect::result_t> &results,
                                          uint16_t width,
                                          uint16_t height,
                                          int64_t frame_timestamp_us)
{
    const int64_t now_us = esp_timer_get_time();
    const dl::detect::result_t *best_targets[3] = {};
    for (const auto &result : results) {
        if (result.score < YOLO_VEHICLE_MIN_CONFIDENCE || !is_vehicle_category(result.category) ||
            result.box.size() < 4 || is_oversized_detection(result, width, s_frame_height)) {
            continue;
        }

        int direction = box_direction_index(result.box, width);
        if (direction < 0) {
            continue;
        }

        if (best_targets[direction] == nullptr ||
            result.score > best_targets[direction]->score) {
            best_targets[direction] = &result;
        }
    }

    bool has_target = false;
    for (const auto *target : best_targets) {
        if (target != nullptr) {
            has_target = true;
            break;
        }
    }
    speech_vision_observation_t vision = {};
    vision.object = SPEECH_OBJECT_PEDESTRIAN;
    vision.frame_width = width;
    vision.frame_height = height;
    vision.timestamp_us = frame_timestamp_us;
    vision.ttl_ms = YOLO_VEHICLE_OBSERVATION_TTL_MS;
    vision.health = SPEECH_OBSERVATION_HEALTH_OK;
    if (!has_target) {
        speech_semantics_submit_vision(&vision);
        return;
    }

    if (now_us < s_next_cn_alert_us) {
        return;
    }
    s_next_cn_alert_us = now_us + YOLO_VEHICLE_CN_ALERT_INTERVAL_US;

    for (int direction = 0; direction < 3; direction++) {
        const dl::detect::result_t *target = best_targets[direction];
        if (target == nullptr) {
            continue;
        }

        printf("%s有%s\r\n",
               box_direction_name_zh(direction),
               vehicle_category_name_zh(target->category));
    }
    for (int direction = 0; direction < 3; direction++) {
        const dl::detect::result_t *target = best_targets[direction];
        if (target == nullptr) {
            continue;
        }
        vision.count++;
        if (direction == 0) {
            vision.left_count++;
        } else if (direction == 2) {
            vision.right_count++;
        } else {
            vision.center_count++;
        }
        const uint32_t target_area = static_cast<uint32_t>(target->box_area());
        if (direction == 1 || (vision.center_count == 0 && target_area > vision.nearest_area)) {
            vision.nearest_area = target_area;
        }
    }
    if (vision.count > 0) {
        speech_semantics_submit_vision(&vision);
    }
    fflush(stdout);
}

static void log_detection_results(const std::list<dl::detect::result_t> &results,
                                  uint16_t width,
                                  uint32_t frame_id,
                                  uint32_t infer_ms,
                                  uint32_t frame_age_ms,
                                  uint32_t overwritten_frames)
{
    uint32_t vehicle_count = 0;
    const dl::detect::result_t *top_result = nullptr;
    for (const auto &result : results) {
        if (result.box.size() >= 4 && (top_result == nullptr || result.score > top_result->score)) {
            top_result = &result;
        }
        if (result.score < YOLO_VEHICLE_MIN_CONFIDENCE || !is_vehicle_category(result.category) ||
            result.box.size() < 4 || is_oversized_detection(result, width, s_frame_height)) {
            continue;
        }
        vehicle_count++;
    }

    const int64_t log_now_us = esp_timer_get_time();
    bool should_log = false;
    if (vehicle_count > 0) {
        should_log = log_now_us >= s_next_hit_log_us;
        if (should_log) {
            s_next_hit_log_us = log_now_us + YOLO_VEHICLE_HIT_LOG_INTERVAL_US;
        }
    } else if (log_now_us >= s_next_idle_log_us) {
        should_log = true;
        s_next_idle_log_us = log_now_us + YOLO_VEHICLE_IDLE_LOG_INTERVAL_US;
    }

    if (should_log) {
        if (top_result != nullptr) {
            ESP_LOGI(TAG,
                     "[YOLO] frame=%" PRIu32 " infer_ms=%" PRIu32
                     " age_ms=%" PRIu32 " raw=%u pedestrians=%" PRIu32
                     " top=%s(category=%d, conf=%.2f) overwritten=%" PRIu32,
                     frame_id,
                     infer_ms,
                     frame_age_ms,
                     static_cast<unsigned>(results.size()),
                     vehicle_count,
                     coco_category_name(top_result->category),
                     top_result->category,
                     static_cast<double>(top_result->score),
                     overwritten_frames);
        } else {
            ESP_LOGI(TAG,
                     "[YOLO] frame=%" PRIu32 " infer_ms=%" PRIu32
                     " age_ms=%" PRIu32 " raw=0 pedestrians=0 overwritten=%" PRIu32,
                     frame_id,
                     infer_ms,
                     frame_age_ms,
                     overwritten_frames);
        }
    }

    if (!should_log || vehicle_count == 0) {
        return;
    }

    for (const auto &result : results) {
        if (result.score < YOLO_VEHICLE_MIN_CONFIDENCE || !is_vehicle_category(result.category) ||
            result.box.size() < 4 || is_oversized_detection(result, width, s_frame_height)) {
            continue;
        }

        const std::vector<int> &box = result.box;
        ESP_LOGI(TAG,
                 "[YOLO] %s conf=%.2f box=(%d,%d,%d,%d) dir=%s area=%d",
                 vehicle_category_name(result.category),
                 static_cast<double>(result.score),
                 box[0],
                 box[1],
                 box[2],
                 box[3],
                 box_direction(box, width),
                 result.box_area());
    }
}

static void yolo_vehicle_debug_task(void *arg)
{
    (void)arg;
    esp_err_t metrics_ret = runtime_metrics_register_task("pico_detect", xTaskGetCurrentTaskHandle());
    if (metrics_ret != ESP_OK) {
        ESP_LOGW(TAG, "[YOLO] failed to register worker metrics: %s",
                 esp_err_to_name(metrics_ret));
    }
    uint32_t recovery_delay_ms = YOLO_VEHICLE_RECOVERY_INITIAL_MS;
    bool detector_was_unavailable = false;

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        while (true) {
            bool have_frame = false;
            uint32_t frame_id = 0;
            int64_t submit_us = 0;
            int64_t frame_timestamp_us = 0;
            uint32_t overwritten_frames = 0;

            if (xSemaphoreTake(s_frame_lock, portMAX_DELAY) != pdTRUE) {
                break;
            }
            if (s_frame_ready) {
                have_frame = true;
                frame_id = s_ready_frame_id;
                submit_us = s_ready_submit_us;
                frame_timestamp_us = s_ready_frame_timestamp_us;
                overwritten_frames = s_overwritten_pending_frames + s_dropped_busy_frames;
                s_overwritten_pending_frames = 0;
                s_dropped_busy_frames = 0;
                s_frame_ready = false;
                s_inference_active = true;
            }
            xSemaphoreGive(s_frame_lock);

            if (!have_frame) {
                break;
            }

            if (s_detector == nullptr) {
                const esp_err_t init_ret = yolo_vehicle_debug_init();
                if (init_ret != ESP_OK) {
                    detector_was_unavailable = true;
                    publish_vision_status(SPEECH_OBSERVATION_HEALTH_UNAVAILABLE,
                                          esp_timer_get_time());
                    finish_yolo_warmup(false);
                    mark_inference_idle();
                    ESP_LOGW(TAG,
                             "[PICO] detector unavailable: %s; retrying in %" PRIu32 " ms",
                             esp_err_to_name(init_ret),
                             recovery_delay_ms);
                    vTaskDelay(pdMS_TO_TICKS(recovery_delay_ms));
                    recovery_delay_ms = recovery_delay_ms < YOLO_VEHICLE_RECOVERY_MAX_MS / 2
                                            ? recovery_delay_ms * 2
                                            : YOLO_VEHICLE_RECOVERY_MAX_MS;
                    continue;
                }
            }

            if (s_first_run) {
                s_first_run = false;
                ESP_LOGI(TAG, "[YOLO] first inference may include lazy model load time");
                log_yolo_pressure("first_infer_before");
            }

            dl::image::img_t img = {
                .data = s_frame_buffer,
                .width = s_frame_width,
                .height = s_frame_height,
                .pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565LE,
            };

            const int64_t infer_start_us = esp_timer_get_time();
            const int64_t age_origin_us = frame_timestamp_us > 0 ? frame_timestamp_us : submit_us;
            const uint32_t frame_age_ms =
                age_origin_us > 0 && infer_start_us >= age_origin_us
                    ? static_cast<uint32_t>((infer_start_us - age_origin_us) / 1000)
                    : 0;
            bool log_pressure_this_frame = false;
            if (infer_start_us >= s_next_pressure_log_us) {
                s_next_pressure_log_us = infer_start_us + YOLO_VEHICLE_PRESSURE_LOG_INTERVAL_US;
                log_pressure_this_frame = true;
                log_yolo_pressure("infer_before");
            }
            std::list<dl::detect::result_t> *results_ptr = nullptr;
            const bool first_inference = !s_warmup_done;
            if (first_inference) {
                runtime_gate_set_yolo_warmup_active(true);
            }
            try {
                results_ptr = &s_detector->run(img);
            } catch (const std::exception &e) {
                ESP_LOGE(TAG, "[YOLO] inference threw exception: %s", e.what());
            } catch (...) {
                ESP_LOGE(TAG, "[YOLO] inference threw unknown exception");
            }
            if (results_ptr == nullptr) {
                detector_was_unavailable = true;
                publish_vision_status(SPEECH_OBSERVATION_HEALTH_UNAVAILABLE,
                                      esp_timer_get_time());
                finish_yolo_warmup(false);
                release_detector();
                mark_inference_idle();
                ESP_LOGW(TAG,
                         "[PICO] inference unavailable; rebuilding detector in %" PRIu32 " ms",
                         recovery_delay_ms);
                vTaskDelay(pdMS_TO_TICKS(recovery_delay_ms));
                recovery_delay_ms = recovery_delay_ms < YOLO_VEHICLE_RECOVERY_MAX_MS / 2
                                        ? recovery_delay_ms * 2
                                        : YOLO_VEHICLE_RECOVERY_MAX_MS;
                continue;
            }
            finish_yolo_warmup(true);
            if (detector_was_unavailable) {
                publish_vision_status(SPEECH_OBSERVATION_HEALTH_OK, esp_timer_get_time());
                detector_was_unavailable = false;
                ESP_LOGI(TAG, "[PICO] detector recovered after successful inference");
            }
            recovery_delay_ms = YOLO_VEHICLE_RECOVERY_INITIAL_MS;
            std::list<dl::detect::result_t> &results = *results_ptr;
            const uint32_t infer_ms = static_cast<uint32_t>((esp_timer_get_time() - infer_start_us) / 1000);
            runtime_metrics_record(RUNTIME_METRIC_INFERENCE_US, infer_ms * 1000);
            runtime_metrics_record(RUNTIME_METRIC_CAMERA_FRAME_AGE_US, frame_age_ms * 1000);
            if (overwritten_frames > 0) {
                runtime_metrics_record(RUNTIME_METRIC_FRAME_OVERWRITTEN_COUNT, overwritten_frames);
            }
            if (log_pressure_this_frame) {
                log_yolo_pressure("infer_after");
            }

            print_chinese_vehicle_alerts(results,
                                         s_frame_width,
                                         s_frame_height,
                                         frame_timestamp_us);

            log_detection_results(results,
                                  s_frame_width,
                                  frame_id,
                                  infer_ms,
                                  frame_age_ms,
                                  overwritten_frames);

            mark_inference_idle();

            vTaskDelay(pdMS_TO_TICKS(YOLO_VEHICLE_POST_INFER_YIELD_MS));
        }
    }
}

esp_err_t yolo_vehicle_debug_init(void)
{
    if (s_detector != nullptr) {
        return ESP_OK;
    }

    PedestrianDetect *detector = nullptr;
    try {
        detector = new (std::nothrow) PedestrianDetect(nullptr, PedestrianDetect::PICO_S8_V1);
        if (detector != nullptr) {
            detector->set_score_thr(YOLO_VEHICLE_MIN_CONFIDENCE);
            detector->set_nms_thr(YOLO_VEHICLE_NMS_THRESHOLD);
        }
    } catch (const std::exception &e) {
        ESP_LOGE(TAG, "[PICO] detector construction threw exception: %s", e.what());
        delete detector;
        return ESP_FAIL;
    } catch (...) {
        ESP_LOGE(TAG, "[PICO] detector construction threw unknown exception");
        delete detector;
        return ESP_FAIL;
    }
    if (detector == nullptr) {
        ESP_LOGE(TAG, "[PICO] failed to allocate PedestrianDetect wrapper");
        return ESP_ERR_NO_MEM;
    }

    s_detector = detector;
    ESP_LOGI(TAG,
             "[PICO] pedestrian detector ready: model=pedestrian_detect_pico_s8_v1 min_conf=%.2f mode=bounded-latest"
             " hit_log_ms=%" PRId64
             " post_yield_ms=%" PRIu32 " free_internal=%u free_spiram=%u",
             static_cast<double>(YOLO_VEHICLE_MIN_CONFIDENCE),
             YOLO_VEHICLE_HIT_LOG_INTERVAL_US / 1000,
             YOLO_VEHICLE_POST_INFER_YIELD_MS,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    ESP_LOGI(TAG, "[PICO] detector category: pedestrian");
    return ESP_OK;
}

esp_err_t yolo_vehicle_debug_start_rgb565(uint16_t width, uint16_t height)
{
    if (!s_warmup_prepared && !s_warmup_done) {
        s_warmup_prepared = true;
        runtime_gate_prepare_yolo_warmup();
    }

    esp_err_t ret = ensure_frame_storage(width, height);
    if (ret != ESP_OK) {
        finish_yolo_warmup(false);
        return ret;
    }

    if (s_task_handle != nullptr) {
        return ESP_OK;
    }

    ret = yolo_vehicle_debug_init();
    if (ret != ESP_OK) {
        publish_vision_status(SPEECH_OBSERVATION_HEALTH_UNAVAILABLE,
                              esp_timer_get_time());
        finish_yolo_warmup(false);
        ESP_LOGW(TAG,
                 "[PICO] initial detector allocation failed: %s; worker will retry",
                 esp_err_to_name(ret));
    }

    BaseType_t task_ret = xTaskCreate(yolo_vehicle_debug_task,
                                      "yolo_vehicle",
                                      YOLO_VEHICLE_TASK_STACK_BYTES,
                                      nullptr,
                                      YOLO_VEHICLE_TASK_PRIORITY,
                                      &s_task_handle);
    if (task_ret != pdPASS) {
        s_task_handle = nullptr;
        finish_yolo_warmup(false);
        ESP_LOGE(TAG, "[YOLO] failed to create async worker task");
        return ESP_ERR_NO_MEM;
    }

    if (!s_worker_started_log) {
        s_worker_started_log = true;
        ESP_LOGI(TAG, "[YOLO] async worker started: priority=%u stack=%u bytes",
                 static_cast<unsigned>(YOLO_VEHICLE_TASK_PRIORITY),
                 static_cast<unsigned>(YOLO_VEHICLE_TASK_STACK_BYTES));
    }
    return ESP_OK;
}

bool yolo_vehicle_debug_submit_rgb565_frame(const void *frame,
                                            size_t bytesused,
                                            uint16_t width,
                                            uint16_t height,
                                            uint32_t frame_id,
                                            int64_t frame_timestamp_us)
{
    if (frame == nullptr || width == 0 || height == 0) {
        return false;
    }

    if (s_frame_lock == nullptr || s_frame_buffer == nullptr) {
        if (yolo_vehicle_debug_start_rgb565(width, height) != ESP_OK) {
            return false;
        }
    }

    const size_t expected_bytes = static_cast<size_t>(width) * height * RGB565_BYTES_PER_PIXEL;
    if (bytesused < expected_bytes) {
        if (!s_short_frame_warned) {
            s_short_frame_warned = true;
            ESP_LOGW(TAG, "[YOLO] skip short frame: bytes=%u expected=%u",
                     static_cast<unsigned>(bytesused),
                     static_cast<unsigned>(expected_bytes));
        }
        return false;
    }

    if (width != s_frame_width || height != s_frame_height || expected_bytes != s_frame_bytes) {
        ESP_LOGW(TAG, "[YOLO] skip frame with unexpected size: %ux%u expected=%ux%u",
                 width,
                 height,
                 s_frame_width,
                 s_frame_height);
        return false;
    }

    const int64_t now_us = esp_timer_get_time();
    if (now_us < s_next_accept_us) {
        return false;
    }

    TaskHandle_t task_handle = nullptr;

    if (xSemaphoreTake(s_frame_lock, 0) != pdTRUE) {
        return false;
    }

    if (s_task_handle == nullptr) {
        xSemaphoreGive(s_frame_lock);
        return false;
    }

    if (s_inference_active) {
        s_dropped_busy_frames++;
        xSemaphoreGive(s_frame_lock);
        return false;
    }

    memcpy(s_frame_buffer, frame, expected_bytes);

    if (s_frame_ready) {
        s_overwritten_pending_frames++;
    }
    s_frame_ready = true;
    s_ready_frame_id = frame_id;
    s_ready_submit_us = now_us;
    s_ready_frame_timestamp_us = frame_timestamp_us > 0 && frame_timestamp_us <= now_us
                                     ? frame_timestamp_us
                                     : now_us;
    s_next_accept_us = now_us + YOLO_VEHICLE_ACCEPT_INTERVAL_US;
    task_handle = s_task_handle;

    xSemaphoreGive(s_frame_lock);

    if (task_handle != nullptr) {
        xTaskNotifyGive(task_handle);
    }
    return true;
}
