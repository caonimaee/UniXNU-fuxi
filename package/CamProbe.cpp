// SPDX-License-Identifier: BSD-2-Clause-Patent
// sheng board entry of the QcomCamss driver: LegacyDisplayProbe.cpp calls this
// once the display and the other board services are up, and it hands the probe
// to its own kernel thread so a slow CSI PHY window never delays the boot path.
//
// Boot argument cam, read here:
//   absent  stage 1 probe (power, reset, version) and power the domain back down,
//           so a default boot costs no extra leakage and no command-line byte
//   cam=0   disabled
//   cam=1   stage 1 and leave CAMCC on (for a second probe that needs the clocks)
//   cam=2   stage 1 and power back down explicitly
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>

extern "C" int qcom_camss_probe(unsigned cam);
extern "C" volatile uint32_t native_cam_stats[24];

static void worker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "fuxi-cam");
    unsigned cam = 2;
    PE_parse_boot_argn("cam", &cam, sizeof cam);
    // The display path is already up by now; give the CAMCC power domain the
    // same settling time the USB and touch probes take.
    IOSleep(3000);
    qcom_camss_probe(cam);
    thread_terminate(current_thread());
}

extern "C" void sheng_camera_probe(void) {
    if (native_cam_stats[0] || native_cam_stats[15]) return;
    unsigned cam = 2;
    if (PE_parse_boot_argn("cam", &cam, sizeof cam) && cam == 0) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
