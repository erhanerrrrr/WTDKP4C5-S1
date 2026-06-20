#include "human_face_detect.hpp"
#include "esp_log.h"

#include <cstring>

#if CONFIG_HUMAN_FACE_DETECT_MODEL_IN_FLASH_RODATA
extern const uint8_t human_face_detect_espdl[] asm("_binary_human_face_detect_espdl_start");
static const char *path = (const char *)human_face_detect_espdl;
#elif CONFIG_HUMAN_FACE_DETECT_MODEL_IN_FLASH_PARTITION
static const char *path = "human_face_det";
#endif
namespace human_face_detect {

MSR::MSR(const char *model_name)
{
#if !CONFIG_HUMAN_FACE_DETECT_MODEL_IN_SDCARD
    m_model = new dl::Model(
        path, model_name, static_cast<fbs::model_location_type_t>(CONFIG_HUMAN_FACE_DETECT_MODEL_LOCATION));
#else
    m_model =
        new dl::Model(model_name, static_cast<fbs::model_location_type_t>(CONFIG_HUMAN_FACE_DETECT_MODEL_LOCATION));
#endif
    m_image_preprocessor = new dl::image::ImagePreprocessor(m_model, {0, 0, 0}, {1, 1, 1}, true);
    m_postprocessor = new dl::detect::MSRPostprocessor(m_model,
                                                       m_image_preprocessor,
                                                       0.5,
                                                       0.5,
                                                       10,
                                                       {{8, 8, 9, 9, {{16, 16}, {32, 32}}},
                                                        {16, 16, 9, 9, {{64, 64}, {128, 128}}}});
}

MNP::MNP(const char *model_name)
{
#if !CONFIG_HUMAN_FACE_DETECT_MODEL_IN_SDCARD
    m_model = new dl::Model(
        path, model_name, static_cast<fbs::model_location_type_t>(CONFIG_HUMAN_FACE_DETECT_MODEL_LOCATION));
#else
    m_model =
        new dl::Model(model_name, static_cast<fbs::model_location_type_t>(CONFIG_HUMAN_FACE_DETECT_MODEL_LOCATION));
#endif
    m_image_preprocessor = new dl::image::ImagePreprocessor(m_model, {0, 0, 0}, {1, 1, 1}, true);
    m_postprocessor =
        new dl::detect::MNPPostprocessor(m_model, m_image_preprocessor, 0.5, 0.5, 10, {{1, 1, 0, 0, {{48, 48}}}});
}

MNP::~MNP()
{
    if (m_model) {
        delete m_model;
        m_model = nullptr;
    }
    if (m_image_preprocessor) {
        delete m_image_preprocessor;
        m_image_preprocessor = nullptr;
    }
    if (m_postprocessor) {
        delete m_postprocessor;
        m_postprocessor = nullptr;
    }
};

std::list<dl::detect::result_t> &MNP::run(const dl::image::img_t &img, std::list<dl::detect::result_t> &candidates)
{
    dl::tool::Latency latency[3] = {dl::tool::Latency(10), dl::tool::Latency(10), dl::tool::Latency(10)};
    m_postprocessor->clear_result();
    for (auto &candidate : candidates) {
        int center_x = (candidate.box[0] + candidate.box[2]) >> 1;
        int center_y = (candidate.box[1] + candidate.box[3]) >> 1;
        int side = DL_MAX(candidate.box[2] - candidate.box[0], candidate.box[3] - candidate.box[1]);
        candidate.box[0] = center_x - (side >> 1);
        candidate.box[1] = center_y - (side >> 1);
        candidate.box[2] = candidate.box[0] + side;
        candidate.box[3] = candidate.box[1] + side;
        candidate.limit_box(img.width, img.height);

        latency[0].start();
        m_image_preprocessor->preprocess(img, candidate.box);
        latency[0].end();

        latency[1].start();
        m_model->run();
        latency[1].end();

        latency[2].start();
        m_postprocessor->postprocess();
        latency[2].end();
    }
    m_postprocessor->nms();
    std::list<dl::detect::result_t> &result = m_postprocessor->get_result(img.width, img.height);
    if (candidates.size() > 0) {
        latency[0].print("detect", "preprocess");
        latency[1].print("detect", "forward");
        latency[2].print("detect", "postprocess");
    }
    return result;
}

MSRMNP::~MSRMNP()
{
    if (m_msr) {
        delete m_msr;
        m_msr = nullptr;
    }
    if (m_mnp) {
        delete m_mnp;
        m_mnp = nullptr;
    }
}

std::list<dl::detect::result_t> &MSRMNP::run(const dl::image::img_t &img)
{
    std::list<dl::detect::result_t> &candidates = m_msr->run(img);
    return m_mnp->run(img, candidates);
}

dl::detect::Detect &MSRMNP::set_score_thr(float score_thr, int idx)
{
    if (idx == 0) {
        m_msr->set_score_thr(score_thr);
    } else if (idx == 1) {
        m_mnp->set_score_thr(score_thr);
    }
    return *this;
}

dl::detect::Detect &MSRMNP::set_nms_thr(float nms_thr, int idx)
{
    if (idx == 0) {
        m_msr->set_nms_thr(nms_thr);
    } else if (idx == 1) {
        m_mnp->set_nms_thr(nms_thr);
    }
    return *this;
}

dl::Model *MSRMNP::get_raw_model(int idx)
{
    if (idx == 0) {
        return m_msr->get_raw_model();
    } else if (idx == 1) {
        return m_mnp->get_raw_model();
    }
    return nullptr;
}

} // namespace human_face_detect

HumanFaceDetect::HumanFaceDetect(const char *sdcard_model_dir, model_type_t model_type) : m_model_type(model_type)
{
    m_model = nullptr;
    m_score_thr[0] = 0.5;
    m_score_thr[1] = 0.5;
    m_nms_thr[0] = 0.5;
    m_nms_thr[1] = 0.5;
    m_sdcard_model_dir[0] = '\0';
    if (sdcard_model_dir) {
        strncpy(m_sdcard_model_dir, sdcard_model_dir, sizeof(m_sdcard_model_dir) - 1);
        m_sdcard_model_dir[sizeof(m_sdcard_model_dir) - 1] = '\0';
    }
}

void HumanFaceDetect::load_model()
{
    if (m_model) {
        return;
    }

    switch (m_model_type) {
    case model_type_t::MSRMNP_S8_V1: {
#if CONFIG_HUMAN_FACE_DETECT_MSRMNP_S8_V1
#if !CONFIG_HUMAN_FACE_DETECT_MODEL_IN_SDCARD
        m_model =
            new human_face_detect::MSRMNP("human_face_detect_msr_s8_v1.espdl", "human_face_detect_mnp_s8_v1.espdl");
#else
        if (m_sdcard_model_dir[0] != '\0') {
            char msr_dir[128];
            snprintf(msr_dir, sizeof(msr_dir), "%s/human_face_detect_msr_s8_v1.espdl", m_sdcard_model_dir);
            char mnp_dir[128];
            snprintf(mnp_dir, sizeof(mnp_dir), "%s/human_face_detect_mnp_s8_v1.espdl", m_sdcard_model_dir);
            m_model = new human_face_detect::MSRMNP(msr_dir, mnp_dir);
        } else {
            ESP_LOGE("human_face_detect", "please pass sdcard mount point as parameter.");
        }
#endif
#else
        ESP_LOGE("human_face_detect", "human_face_detect_msrmnp_s8_v1 is not selected in menuconfig.");
#endif
        break;
    }
    }

    if (m_model) {
        m_model->set_score_thr(m_score_thr[0], 0);
        m_model->set_score_thr(m_score_thr[1], 1);
        m_model->set_nms_thr(m_nms_thr[0], 0);
        m_model->set_nms_thr(m_nms_thr[1], 1);
    }
}
