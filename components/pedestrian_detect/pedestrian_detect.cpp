#include "pedestrian_detect.hpp"
#include "esp_log.h"

#include <cstring>

#if CONFIG_PEDESTRIAN_DETECT_MODEL_IN_FLASH_RODATA
extern const uint8_t pedestrian_detect_espdl[] asm("_binary_pedestrian_detect_espdl_start");
static const char *path = (const char *)pedestrian_detect_espdl;
#elif CONFIG_PEDESTRIAN_DETECT_MODEL_IN_FLASH_PARTITION
static const char *path = "pedestrian_det";
#endif
namespace pedestrian_detect {

Pico::Pico(const char *model_name)
{
#if !CONFIG_PEDESTRIAN_DETECT_MODEL_IN_SDCARD
    m_model = new dl::Model(
        path, model_name, static_cast<fbs::model_location_type_t>(CONFIG_PEDESTRIAN_DETECT_MODEL_LOCATION));
#else
    m_model =
        new dl::Model(model_name, static_cast<fbs::model_location_type_t>(CONFIG_PEDESTRIAN_DETECT_MODEL_LOCATION));
#endif
    m_image_preprocessor = new dl::image::ImagePreprocessor(m_model, {0, 0, 0}, {1, 1, 1});
    m_postprocessor = new dl::detect::PicoPostprocessor(
        m_model, m_image_preprocessor, 0.5, 0.5, 10, {{8, 8, 4, 4}, {16, 16, 8, 8}, {32, 32, 16, 16}});
}

} // namespace pedestrian_detect

PedestrianDetect::PedestrianDetect(const char *sdcard_model_dir, model_type_t model_type) : m_model_type(model_type)
{
    m_model = nullptr;
    m_score_thr[0] = 0.5;
    m_nms_thr[0] = 0.5;
    m_sdcard_model_dir[0] = '\0';
    if (sdcard_model_dir) {
        strncpy(m_sdcard_model_dir, sdcard_model_dir, sizeof(m_sdcard_model_dir) - 1);
        m_sdcard_model_dir[sizeof(m_sdcard_model_dir) - 1] = '\0';
    }
}

void PedestrianDetect::load_model()
{
    if (m_model) {
        return;
    }

    switch (m_model_type) {
    case model_type_t::PICO_S8_V1:
#if CONFIG_PEDESTRIAN_DETECT_PICO_S8_V1
#if !CONFIG_PEDESTRIAN_DETECT_MODEL_IN_SDCARD
        m_model = new pedestrian_detect::Pico("pedestrian_detect_pico_s8_v1.espdl");
#else
        if (m_sdcard_model_dir[0] != '\0') {
            char pico_dir[128];
            snprintf(pico_dir, sizeof(pico_dir), "%s/pedestrian_detect_pico_s8_v1.espdl", m_sdcard_model_dir);
            m_model = new pedestrian_detect::Pico(pico_dir);
        } else {
            ESP_LOGE("human_face_detect", "please pass sdcard mount point as parameter.");
        }
#endif
#else
        ESP_LOGE("pedestrian_detect", "pedestrian_detect_s8_v1 is not selected in menuconfig.");
#endif
        break;
    }

    if (m_model) {
        m_model->set_score_thr(m_score_thr[0], 0);
        m_model->set_nms_thr(m_nms_thr[0], 0);
    }
}
