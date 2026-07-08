#pragma once

#include <stdbool.h>

#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

void runtime_gate_prepare_yolo_warmup(void);
void runtime_gate_set_yolo_warmup_active(bool active);
void runtime_gate_set_yolo_warmup_done(void);
void runtime_gate_wait_cloud_allowed(void);
void runtime_gate_wait_yolo_warmup_done(void);

#ifdef __cplusplus
}
#endif
