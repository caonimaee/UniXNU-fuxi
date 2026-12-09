# QcomCamss — fuxi camera bring-up, stage 1

Read-only probe for the SM8550 camera front end on Xiaomi 13 (fuxi). It proves the
CAMCC power domain, the CSI PHY clock gates and the CSI PHY register windows are
reachable from XNU before any sensor code is written. It does not touch CCI, the
sensors, IFE/CSID or MIPI.

## What it does

1. `cam=0` (default): loads, logs one line, touches no register.
2. `cam=1`: maps CAMCC, powers `titan_top_gdsc`, enables the five `cam_cc_csiphyN_clk`
   branches, resets each CSIPHY, reads its 32-bit hardware version, leaves everything on.
3. `cam=2`: same, then powers the branches and the power domain back down to show the
   gates actually move.

Every access is conditional: a branch whose halt bit never clears is skipped, because
reading an unclocked CSI PHY window can stall the interconnect.

## Register facts and where they come from

| Value | Meaning | Source |
| --- | --- | --- |
| `0x0acc0000` | CAMCC base | `sm8550.dtsi` camcc node |
| `0x14058` | `cam_cc_titan_top_gdsc` gdscr | `drivers/clk/qcom/camcc-sm8550.c` |
| `0x15ab0` `0x15be8` `0x15d1c` `0x15e50` `0x15f84` | `cam_cc_csiphy0..4_clk` enable | `camcc-sm8550.c` |
| `0x11290` | `cam_cc_cphy_rx_clk_src` cmd_rcgr | `camcc-sm8550.c` |
| `0x0ace4000`..`0x0acec000` | CSIPHY0..4 base, 0x2000 each | `sm8550.dtsi` |
| `+0x1000` | CSIPHY common block for CAMSS_8550 | `camss-csiphy-3ph-1-0.c` `csiphy_init` |
| `+0x1000` write 1/0 | CSIPHY software reset | `csiphy_reset` |
| `+0x1014` BIT(7) | clock lane enable | `COMMON_CTRL5` |
| `+0x1018` BIT(0)/BIT(1) | `PWRDN_B`, `SHOW_REV_ID` | `COMMON_CTRL6` |
| `+0x10e0..0x10ec` | version bytes, low byte first | `csiphy_hw_version_read` |

SM8550 uses `csiphy_ops_3ph_1_0` for all five PHYs (`camss.c`,
`csiphy_res_8550`), which is why the common block sits at `+0x1000` rather than
the older `+0x800`.

## Build wiring still required

Nothing here compiles into the image yet: `feeds.toml` pulls components from git, so
this directory has to become a component source (its own repository, or a fork of
`UniXNU-sm8550-common`) and then be referenced from `feeds.toml`, `configs/fuxi_defconfig`
and the `[[area]]` record in `porting.toml` before `package-upstream.yml` can produce a
kernel that contains it.

## Reading the result on device

`native_cam_stats[]` follows the same convention as `native_usb_stats[]` in
`QcomDwc3`: index 0 is the stage, negative when a step failed. With `cam=1` the serial
console shows one `fuxi-cam:` line per CSIPHY; version `0x00000000` or `0xffffffff`
means the window answered but the block is not really up.
