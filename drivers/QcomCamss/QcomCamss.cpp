// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8550 (kalama / fuxi) camera front end, stage 1: read-only CAMSS probe.
//
// Scope, deliberately small: bring the CAMCC power domain and the five CSIPHY
// branch clocks up, reset each CSIPHY, read its hardware version, and publish
// the results. No CCI transaction, no sensor power, no MIPI stream.
//
// A read of an unclocked CSI PHY can stall the NoC, so every CSIPHY register
// access below happens only after titan_top_gdsc reports power-up and that
// PHY's branch clock clears its halt bit; otherwise the probe records the
// stage that failed and stops.
//
// Hardware facts and their sources:
//   CAMCC base 0x0acc0000                     sm8550.dtsi camcc@acc0000
//   titan_top_gdsc gdscr 0x14058              clk/qcom/camcc-sm8550.c cam_cc_titan_top_gdsc
//   csiphy0..4 branch enable 0x15ab0 0x15be8  camcc-sm8550.c cam_cc_csiphyN_clk
//                              0x15d1c 0x15e50 0x15f84
//   cam_cc_cphy_rx_clk_src cmd_rcgr 0x11290   camcc-sm8550.c
//   CSIPHY0..4 base 0x0ace4000 .. 0x0acec000 sm8550.dtsi csiphy@...
//   CSIPHY common block +0x1000              camss-csiphy-3ph-1-0.c csiphy_init (CAMSS_8550)
//   CTRL0 reset / CTRL5 clk / CTRL6 pwr      camss-csiphy-3ph-1-0.c
//   version status 12..15 at +0xb0+0x4n      camss-csiphy-3ph-1-0.c csiphy_hw_version_read
//
// Boot arguments (read by package/CamProbe.cpp):
//   cam=0  (default) nothing runs, no register is touched
//   cam=1  CAMCC + CSIPHY power/clock/reset/version probe, then leave them on
//   cam=2  cam=1 plus a second pass that powers the branches back down, which
//          proves the clock gate really moves on this board
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
// [0] stage, negative when a step failed; [1] titan_top_gdscr before, [2] after;
// [3] cphy_rx_clk_src cmd, [4] cfg; [5..9] csiphy0..4 branch after enable;
// [10..14] csiphy0..4 hw version; [15] probes completed; [16] clock failures;
// [17] cam boot argument; [18] csiphy branch mask asked for.
volatile uint32_t native_cam_stats[24];
}

namespace {

constexpr uint64_t kCamcc = 0x0acc0000, kCamccSize = 0x20000;
constexpr uint32_t kTitanGdscr = 0x14058;
constexpr uint32_t kCphyRxRcgr = 0x11290;
constexpr uint32_t kCsiphyBranch[5] = {0x15ab0, 0x15be8, 0x15d1c, 0x15e50, 0x15f84};
constexpr uint64_t kCsiphy[5] = {0x0ace4000, 0x0ace6000, 0x0ace8000, 0x0acea000, 0x0acec000};
constexpr uint64_t kCsiphySize = 0x2000;

// SM8550 keeps the common block at +0x1000 inside each CSIPHY window.
constexpr uint32_t kCommon = 0x1000;
constexpr uint32_t kCtrlReset = kCommon + 0x4 * 0;   // write 1, wait, write 0
constexpr uint32_t kCtrlClk = kCommon + 0x4 * 5;     // BIT(7) clock lane enable
constexpr uint32_t kCtrlPwr = kCommon + 0x4 * 6;     // BIT(0) PWRDN_B, BIT(1) SHOW_REV_ID
constexpr uint32_t kStatusBase = kCommon + 0xb0;     // status 12..15 hold the version
constexpr uint32_t kPwrUp = 1u << 0;
constexpr uint32_t kShowRev = 1u << 1;
constexpr uint32_t kClkLane = 1u << 7;

struct Region {
    IOMemoryMap *map;
    volatile uint32_t *va;
};

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes) {
    IODeviceMemory *mem = IODeviceMemory::withRange(pa, bytes);
    r.map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    r.va = r.map ? reinterpret_cast<volatile uint32_t *>(r.map->getVirtualAddress()) : nullptr;
    return r.va != nullptr;
}

void unmapRegion(Region &r) {
    if (r.map) r.map->release();
    r.map = nullptr;
    r.va = nullptr;
}

void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }

bool waitBits(volatile uint32_t *reg, uint32_t mask, uint32_t value, unsigned ms) {
    for (unsigned i = 0; i < ms * 10; ++i) {
        if ((*reg & mask) == value) return true;
        IODelay(100);
    }
    return (*reg & mask) == value;
}

// Read-modify-write with the same ordering a regmap_update_bits uses on the
// interconnect: clear CLR bits, set SET bits, barrier, then let the caller poll.
void update32(volatile uint32_t *reg, uint32_t clear, uint32_t set) {
    uint32_t value = *reg;
    value &= ~clear;
    value |= set;
    *reg = value;
    barrier();
}

// titan_top_gdsc: clear SW_COLLAPSE (bit 0), keep RETAIN_FF_ENABLE (bit 11),
// then wait for the power-on status bit.
bool powerDomainUp(Region &camcc, volatile uint32_t *after) {
    volatile uint32_t *reg = camcc.va + kTitanGdscr / 4;
    native_cam_stats[1] = *reg;
    update32(reg, 1u, 1u << 11);
    const bool on = waitBits(reg, 0x80000000u, 0x80000000u, 200);
    if (after) *after = *reg;
    return on;
}

// Branch clock: enable bit 0, halt bit 31 clears once the source runs.
bool branchOn(Region &camcc, uint32_t offset, volatile uint32_t *after) {
    volatile uint32_t *reg = camcc.va + offset / 4;
    update32(reg, 0, 1u);
    const bool ok = waitBits(reg, 0x80000000u, 0, 100);
    if (after) *after = *reg;
    return ok;
}

// Optionally stop the branch again so the probe can show the gate moves.
void branchOff(Region &camcc, uint32_t offset) {
    volatile uint32_t *reg = camcc.va + offset / 4;
    update32(reg, 1u, 0);
    waitBits(reg, 0x80000000u, 0x80000000u, 100);
}

// csiphy_reset + csiphy_hw_version_read from camss-csiphy-3ph-1-0.c, verbatim
// apart from the missing IRQ mask pass (nothing is streaming yet).
uint32_t probeCsiphy(Region &phy) {
    phy.va[kCtrlReset / 4] = 1u;
    IODelay(6000);
    phy.va[kCtrlReset / 4] = 0u;
    update32(phy.va + kCtrlPwr / 4, 0, kShowRev);
    update32(phy.va + kCtrlClk / 4, 0, kClkLane);
    barrier();
    uint32_t version = phy.va[(kStatusBase + 0x4 * 12) / 4] & 0xff;
    version |= (phy.va[(kStatusBase + 0x4 * 13) / 4] & 0xff) << 8;
    version |= (phy.va[(kStatusBase + 0x4 * 14) / 4] & 0xff) << 16;
    version |= (phy.va[(kStatusBase + 0x4 * 15) / 4] & 0xff) << 24;
    return version;
}

}  // namespace

// Called from a kernel thread once IOKit is up, see package/CamProbe.cpp.
extern "C" int qcom_camss_probe(unsigned cam) {
    native_cam_stats[17] = cam;
    if (cam == 0) return 0;

    Region camcc = {};
    if (!mapRegion(camcc, kCamcc, kCamccSize)) {
        native_cam_stats[0] = (uint32_t)-1;
        IOLog("fuxi-cam: stage -1, CAMCC %#llx not mappable\n", kCamcc);
        return -1;
    }

    native_cam_stats[0] = 1;
    if (!powerDomainUp(camcc, &native_cam_stats[2])) {
        native_cam_stats[0] = (uint32_t)-2;
        IOLog("fuxi-cam: stage -2, titan_top_gdsc %#x did not come up\n", camcc.va[kTitanGdscr / 4]);
        unmapRegion(camcc);
        return -2;
    }

    native_cam_stats[0] = 2;
    native_cam_stats[3] = camcc.va[kCphyRxRcgr / 4];
    native_cam_stats[4] = camcc.va[kCphyRxRcgr / 4 + 1];
    IOLog("fuxi-cam: titan_top_gdscr %#x, cphy_rx_clk_src cmd %#x cfg %#x\n",
          camcc.va[kTitanGdscr / 4], native_cam_stats[3], native_cam_stats[4]);

    unsigned failures = 0, asked = 0;
    for (unsigned i = 0; i < 5; ++i) {
        const bool on = branchOn(camcc, kCsiphyBranch[i], &native_cam_stats[5 + i]);
        if (on) asked |= 1u << i;
        else ++failures;
    }
    native_cam_stats[16] = failures;
    native_cam_stats[18] = asked;

    // A halted branch means that CSI PHY has no clock; reading its window from
    // there is the exact access that can lock the interconnect. Only touch the
    // CSIPHY whose clock actually cleared its halt bit.
    for (unsigned i = 0; i < 5; ++i) {
        if (native_cam_stats[5 + i] & 0x80000000u) {
            IOLog("fuxi-cam: csiphy%u branch halted %#x, skipped\n", i, native_cam_stats[5 + i]);
            continue;
        }
        Region phy = {};
        if (!mapRegion(phy, kCsiphy[i], kCsiphySize)) {
            IOLog("fuxi-cam: csiphy%u %#llx not mappable\n", i, kCsiphy[i]);
            continue;
        }
        native_cam_stats[10 + i] = probeCsiphy(phy);
        IOLog("fuxi-cam: csiphy%u version %#x (branch %#x)\n",
              i, native_cam_stats[10 + i], native_cam_stats[5 + i]);
        unmapRegion(phy);
    }

    native_cam_stats[0] = 10;
    native_cam_stats[15] = 1;

    if (cam >= 2) {
        // Power everything back down; cam=2 exists to prove the gates move.
        for (unsigned i = 0; i < 5; ++i) {
            if (!(native_cam_stats[5 + i] & 0x80000000u)) branchOff(camcc, kCsiphyBranch[i]);
        }
        update32(camcc.va + kTitanGdscr / 4, 0, 1u);   // SW_COLLAPSE: domain off again
        native_cam_stats[2] = camcc.va[kTitanGdscr / 4];
        IOLog("fuxi-cam: cam=2 powered down, titan_top_gdscr %#x\n", native_cam_stats[2]);
    }

    native_cam_stats[0] = 100;
    unmapRegion(camcc);
    IOLog("fuxi-cam: probe done, clock failures %u\n", failures);
    return 100;
}
