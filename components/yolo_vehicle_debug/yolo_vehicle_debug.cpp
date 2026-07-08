#include "yolo_vehicle_debug.hpp"

#include <inttypes.h>
#include <exception>
#include <list>
#include <new>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "coco_detect.hpp"
#include "dl_image_define.hpp"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "speech_semantics.h"

static const char *TAG = "yolo_vehicle";

static constexpr float YOLO_VEHICLE_MIN_CONFIDENCE = 0.50f;
static constexpr float YOLO_VEHICLE_NMS_THRESHOLD = 0.70f;
static constexpr int64_t YOLO_VEHICLE_IDLE_LOG_INTERVAL_US = 10 * 1000 * 1000;
static constexpr int64_t YOLO_VEHICLE_HIT_LOG_INTERVAL_US = 2 * 1000 * 1000;
static constexpr int64_t YOLO_VEHICLE_CN_ALERT_INTERVAL_US = 2 * 1000 * 1000;
static constexpr int64_t YOLO_VEHICLE_PENDING_REFRESH_INTERVAL_US = 100 * 1000;
static constexpr int64_t YOLO_VEHICLE_ACCEPT_INTERVAL_US = 1000 * 1000;
static constexpr int64_t YOLO_VEHICLE_PRESSURE_LOG_INTERVAL_US = 5 * 1000 * 1000;
static constexpr uint32_t YOLO_VEHICLE_POST_INFER_YIELD_MS = 30;
static constexpr size_t RGB565_BYTES_PER_PIXEL = 2;
static constexpr uint32_t YOLO_VEHICLE_TASK_STACK_BYTES = 16 * 1024;
static constexpr UBaseType_t YOLO_VEHICLE_TASK_PRIORITY = 3;

static COCODetect *s_detector = nullptr;
static bool s_init_failed = false;
static bool s_first_run = true;
static bool s_short_frame_warned = false;
static int64_t s_next_idle_log_us = 0;
static int64_t s_next_hit_log_us = 0;
static int64_t s_next_cn_alert_us = 0;
static int64_t s_next_accept_us = 0;
static int64_t s_next_pressure_log_us = 0;

static SemaphoreHandle_t s_frame_lock = nullptr;
static TaskHandle_t s_task_handle = nullptr;
static uint8_t *s_frame_buffers[2] = {};
static size_t s_frame_bytes = 0;
static uint16_t s_frame_width = 0;
static uint16_t s_frame_height = 0;
static int s_ready_buffer = -1;
static int s_infer_buffer = -1;
static uint32_t s_ready_frame_id = 0;
static int64_t s_ready_submit_us = 0;
static int64_t s_next_pending_refresh_us = 0;
static uint32_t s_overwritten_pending_frames = 0;
static bool s_worker_started_log = false;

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

static bool is_vehicle_category(int category)
{
    switch (category) {
    case 1: // bicycle
    case 2: // car
    case 3: // motorcycle
    case 5: // bus
    case 6: // train
    case 7: // truck
        return true;
    default:
        return false;
    }
}

static const char *vehicle_category_name(int category)
{
    switch (category) {
    case 1:
        return "bicycle";
    case 2:
        return "car";
    case 3:
        return "motorcycle";
    case 5:
        return "bus";
    case 6:
        return "train";
    case 7:
        return "truck";
    default:
        return "unknown";
    }
}

static const char *vehicle_category_name_zh(int category)
{
    switch (category) {
    case 1:
        return "自行车";
    case 2:
        return "汽车";
    case 3:
        return "摩托车";
    case 5:
        return "公交车";
    case 6:
        return "火车";
    case 7:
        return "卡车";
    default:
        return "目标";
    }
}

static const char *coco_category_name(int category)
{
    static const char *const names[] = {
        "person", "bicycle", "car", "motorcycle", "airplane", "bus", "train", "truck",
        "boat", "traffic light", "fire hydrant", "stop sign", "parking meter", "bench",
        "bird", "cat", "dog", "horse", "sheep", "cow", "elephant", "bear", "zebra",
        "giraffe", "backpack", "umbrella", "handbag", "tie", "suitcase", "frisbee",
        "skis", "snowboard", "sports ball", "kite", "baseball bat", "baseball glove",
        "skateboard", "surfboard", "tennis racket", "bottle", "wine glass", "cup",
        "fork", "knife", "spoon", "bowl", "banana", "apple", "sandwich", "orange",
        "broccoli", "carrot", "hot dog", "pizza", "donut", "cake", "chair", "couch",
        "potted plant", "bed", "dining table", "toilet", "tv", "laptop", "mouse",
        "remote", "keyboard", "cell phone", "microwave", "oven", "toaster", "sink",
        "refrigerator", "book", "clock", "vase", "scissors", "teddy bear", "hair drier",
        "toothbrush",
    };
    if (category < 0 || static_cast<size_t>(category) >= (sizeof(names) / sizeof(names[0]))) {
        return "unknown";
    }
    return names[category];
}

static int box_direction_index(const std::vector<int> &box, uint16_t width)
{
    if (box.size() < 4 || width == 0) {
        return -1;
    }

    const int center_x = (box[0] + box[2]) / 2;
    if (center_x < width / 3) {
        return 0;
    }
    if (center_x > (width * 2) / 3) {
        return 2;
    }
    return 1;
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
    if (s_frame_buffers[0] != nullptr && s_frame_buffers[1] != nullptr) {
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

    for (int i = 0; i < 2; i++) {
        s_frame_buffers[i] = static_cast<uint8_t *>(
            heap_caps_aligned_alloc(16, expected_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (s_frame_buffers[i] == nullptr) {
            ESP_LOGE(TAG, "[YOLO] failed to allocate async frame buffer %d: %u bytes",
                     i,
                     static_cast<unsigned>(expected_bytes));
            for (int j = 0; j <= i; j++) {
                if (s_frame_buffers[j] != nullptr) {
                    heap_caps_free(s_frame_buffers[j]);
                    s_frame_buffers[j] = nullptr;
                }
            }
            return ESP_ERR_NO_MEM;
        }
    }

    s_frame_width = width;
    s_frame_height = height;
    s_frame_bytes = expected_bytes;
    ESP_LOGI(TAG,
             "[YOLO] async frame buffers ready: %ux%u bytes=%u x2 free_spiram=%u",
             width,
             height,
             static_cast<unsigned>(expected_bytes),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    return ESP_OK;
}

static void print_chinese_vehicle_alerts(const std::list<dl::detect::result_t> &results,
                                         uint16_t width)
{
    const int64_t now_us = esp_timer_get_time();
    if (now_us < s_next_cn_alert_us) {
        return;
    }

    const dl::detect::result_t *best_targets[3] = {};
    for (const auto &result : results) {
        if (result.score < YOLO_VEHICLE_MIN_CONFIDENCE || !is_vehicle_category(result.category) ||
            result.box.size() < 4) {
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
    if (!has_target) {
        return;
    }

    s_next_cn_alert_us = now_us + YOLO_VEHICLE_CN_ALERT_INTERVAL_US;

    speech_vision_observation_t vision = {};
    vision.object = SPEECH_OBJECT_VEHICLE;
    vision.frame_width = width;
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
        if (target->box_area() > static_cast<int>(vision.nearest_area)) {
            vision.nearest_area = static_cast<uint32_t>(target->box_area());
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
            result.box.size() < 4) {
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
                     " age_ms=%" PRIu32 " raw=%u vehicles=%" PRIu32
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
                     " age_ms=%" PRIu32 " raw=0 vehicles=0 overwritten=%" PRIu32,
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
            result.box.size() < 4) {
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

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        while (true) {
            int buffer_index = -1;
            uint32_t frame_id = 0;
            int64_t submit_us = 0;
            uint32_t overwritten_frames = 0;

            if (xSemaphoreTake(s_frame_lock, portMAX_DELAY) != pdTRUE) {
                break;
            }
            if (s_ready_buffer >= 0) {
                buffer_index = s_ready_buffer;
                frame_id = s_ready_frame_id;
                submit_us = s_ready_submit_us;
                overwritten_frames = s_overwritten_pending_frames;
                s_overwritten_pending_frames = 0;
                s_ready_buffer = -1;
                s_infer_buffer = buffer_index;
            }
            xSemaphoreGive(s_frame_lock);

            if (buffer_index < 0) {
                break;
            }

            if (s_first_run) {
                s_first_run = false;
                ESP_LOGI(TAG, "[YOLO] first inference may include lazy model load time");
                log_yolo_pressure("first_infer_before");
            }

            dl::image::img_t img = {
                .data = s_frame_buffers[buffer_index],
                .width = s_frame_width,
                .height = s_frame_height,
                .pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565LE,
            };

            const int64_t infer_start_us = esp_timer_get_time();
            const uint32_t frame_age_ms =
                submit_us > 0 ? static_cast<uint32_t>((infer_start_us - submit_us) / 1000) : 0;
            bool log_pressure_this_frame = false;
            if (infer_start_us >= s_next_pressure_log_us) {
                s_next_pressure_log_us = infer_start_us + YOLO_VEHICLE_PRESSURE_LOG_INTERVAL_US;
                log_pressure_this_frame = true;
                log_yolo_pressure("infer_before");
            }
            std::list<dl::detect::result_t> *results_ptr = nullptr;
            try {
                results_ptr = &s_detector->run(img);
            } catch (const std::exception &e) {
                ESP_LOGE(TAG, "[YOLO] inference threw exception: %s; disabling YOLO worker", e.what());
                s_init_failed = true;
                if (xSemaphoreTake(s_frame_lock, portMAX_DELAY) == pdTRUE) {
                    if (s_infer_buffer == buffer_index) {
                        s_infer_buffer = -1;
                    }
                    s_ready_buffer = -1;
                    xSemaphoreGive(s_frame_lock);
                }
                vTaskDelete(NULL);
                return;
            } catch (...) {
                ESP_LOGE(TAG, "[YOLO] inference threw unknown exception; disabling YOLO worker");
                s_init_failed = true;
                if (xSemaphoreTake(s_frame_lock, portMAX_DELAY) == pdTRUE) {
                    if (s_infer_buffer == buffer_index) {
                        s_infer_buffer = -1;
                    }
                    s_ready_buffer = -1;
                    xSemaphoreGive(s_frame_lock);
                }
                vTaskDelete(NULL);
                return;
            }
            if (results_ptr == nullptr) {
                break;
            }
            std::list<dl::detect::result_t> &results = *results_ptr;
            const uint32_t infer_ms = static_cast<uint32_t>((esp_timer_get_time() - infer_start_us) / 1000);
            if (log_pressure_this_frame) {
                log_yolo_pressure("infer_after");
            }

            print_chinese_vehicle_alerts(results, s_frame_width);

            log_detection_results(results,
                                  s_frame_width,
                                  frame_id,
                                  infer_ms,
                                  frame_age_ms,
                                  overwritten_frames);

            if (xSemaphoreTake(s_frame_lock, portMAX_DELAY) == pdTRUE) {
                if (s_infer_buffer == buffer_index) {
                    s_infer_buffer = -1;
                }
                xSemaphoreGive(s_frame_lock);
            }

            vTaskDelay(pdMS_TO_TICKS(YOLO_VEHICLE_POST_INFER_YIELD_MS));
        }
    }
}

esp_err_t yolo_vehicle_debug_init(void)
{
    if (s_detector != nullptr) {
        return ESP_OK;
    }
    if (s_init_failed) {
        return ESP_FAIL;
    }

    s_detector = new (std::nothrow) COCODetect(COCODetect::YOLO11N_320_S8_V1);
    if (s_detector == nullptr) {
        s_init_failed = true;
        ESP_LOGE(TAG, "[YOLO] failed to allocate COCODetect wrapper");
        return ESP_ERR_NO_MEM;
    }

    s_detector->set_score_thr(YOLO_VEHICLE_MIN_CONFIDENCE);
    s_detector->set_nms_thr(YOLO_VEHICLE_NMS_THRESHOLD);
    ESP_LOGI(TAG,
             "[YOLO] vehicle detector ready: model=YOLO11N_320_S8_V1 min_conf=%.2f mode=async-latest"
             " pending_refresh_ms=%" PRId64 " hit_log_ms=%" PRId64
             " post_yield_ms=%" PRIu32 " free_internal=%u free_spiram=%u",
             static_cast<double>(YOLO_VEHICLE_MIN_CONFIDENCE),
             YOLO_VEHICLE_PENDING_REFRESH_INTERVAL_US / 1000,
             YOLO_VEHICLE_HIT_LOG_INTERVAL_US / 1000,
             YOLO_VEHICLE_POST_INFER_YIELD_MS,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    ESP_LOGI(TAG, "[YOLO] vehicle categories: bicycle, car, motorcycle, bus, train, truck");
    return ESP_OK;
}

esp_err_t yolo_vehicle_debug_start_rgb565(uint16_t width, uint16_t height)
{
    esp_err_t ret = yolo_vehicle_debug_init();
    if (ret != ESP_OK) {
        return ret;
    }

    ret = ensure_frame_storage(width, height);
    if (ret != ESP_OK) {
        return ret;
    }

    if (s_task_handle != nullptr) {
        return ESP_OK;
    }

    BaseType_t task_ret = xTaskCreate(yolo_vehicle_debug_task,
                                      "yolo_vehicle",
                                      YOLO_VEHICLE_TASK_STACK_BYTES,
                                      nullptr,
                                      YOLO_VEHICLE_TASK_PRIORITY,
                                      &s_task_handle);
    if (task_ret != pdPASS) {
        s_task_handle = nullptr;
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
                                            uint32_t frame_id)
{
    if (frame == nullptr || width == 0 || height == 0) {
        return false;
    }

    if (s_task_handle == nullptr || s_frame_buffers[0] == nullptr || s_frame_buffers[1] == nullptr) {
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

    const bool worker_busy = (s_infer_buffer >= 0);
    const bool pending_exists = (s_ready_buffer >= 0);
    if (pending_exists && now_us < s_next_pending_refresh_us) {
        xSemaphoreGive(s_frame_lock);
        return false;
    }

    const int write_buffer = pending_exists ? s_ready_buffer : ((s_infer_buffer == 0) ? 1 : 0);
    memcpy(s_frame_buffers[write_buffer], frame, expected_bytes);

    if (pending_exists) {
        s_overwritten_pending_frames++;
    }
    s_ready_buffer = write_buffer;
    s_ready_frame_id = frame_id;
    s_ready_submit_us = now_us;
    s_next_accept_us = now_us + YOLO_VEHICLE_ACCEPT_INTERVAL_US;
    s_next_pending_refresh_us = now_us + YOLO_VEHICLE_PENDING_REFRESH_INTERVAL_US;
    task_handle = s_task_handle;

    xSemaphoreGive(s_frame_lock);

    if (task_handle != nullptr) {
        xTaskNotifyGive(task_handle);
    }
    return true;
}
