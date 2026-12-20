// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Front (SC820CS 8MP) & Rear (SC1320CS 13MP) Camera Driver
// (Phase 2 RO probe + Phase 3 zero-firmware CSIPHY/CSID0/TFE0 RAW10 streaming + Phase 4 IOKit bridge).
#ifndef OPD2515_CAMERA_H
#define OPD2515_CAMERA_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void opd2515_camera_init(void);
void opd2515_camera_set_screen_off(int off);
void opd2515_camera_emergency_off(void);

// Bridge for Opd2515CameraService (IOUserClient -> kernel streaming engine)
int  opd2515_camera_uc_get_caps(uint64_t out[4]);
int  opd2515_camera_uc_start(uint32_t cam_id, uint32_t mode, uint64_t out[4]);
void opd2515_camera_uc_stop(uint32_t cam_id);
int  opd2515_camera_uc_wait_frame(uint64_t last_seq, uint32_t timeout_ms, uint64_t out[4]);
int  opd2515_camera_uc_get_stats(uint64_t out[4]);
void *opd2515_camera_uc_get_shm_desc(void); // returns IOBufferMemoryDescriptor* (not retained)

// Publisher implemented in Opd2515CameraService.cpp
void opd2515_camera_publish_service(void);

#ifdef __cplusplus
}
#endif

#endif // OPD2515_CAMERA_H
