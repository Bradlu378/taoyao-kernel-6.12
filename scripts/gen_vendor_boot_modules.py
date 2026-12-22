#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Build dependency-ordered modules.load lists for Android first-stage init
# in vendor_boot from a flat depmod-indexed directory.

import argparse
import fnmatch
import os
import shutil
import sys

SOFT_EXCLUDE = [
    "6lowpan.ko", "8021q.ko", "9pnet*.ko", "aqc111.ko", "bsd_comp.ko",
    "btbcm.ko", "btsdio.ko", "can*.ko", "cdc-acm.ko", "cdc_eem.ko",
    "ftdi_sio.ko", "hidp.ko", "ieee802154*.ko", "l2tp_*.ko", "mac802154.ko",
    "macsec.ko", "nhc_*.ko", "ppp_*.ko", "pppox.ko", "pptp.ko", "rfcomm.ko",
    "rtl8150.ko", "slcan.ko", "slhc.ko", "usbserial.ko", "usbmon.ko",
    "vcan.ko", "wwan.ko", "xhci-pci-renesas.ko",
    "kheaders.ko", "efivarfs.ko", "open-dice.ko", "pretimeout_dump.ko",
    "pstore_blk.ko", "pstore_zone.ko", "snd-hda-codec-hdmi.ko",
    "snd-soc-audio-graph-card.ko", "snd-soc-simple-card-utils.ko",
    "gnss.ko", "cctrng.ko", "rust_binder.ko", "*_test.ko", "*-test.ko", "lvstest.ko",
]

# Optional on-demand modules shipped in lib/modules/<release>/ without first-stage
# autoload (currently empty: rmnet_shs and rmnet_offload have synchronous genl/hook
# teardown and __module_get pinning on active rmnet_data* interfaces, so autoloading
# them serves Stock HyperOS while allowing clean netmgrd unload on custom ROMs).
ONDEMAND_MODULES = []

HARD_EXCLUDE = [
    "kunit.ko", "*kunit*.ko",
    "virtio*.ko", "vmw_vsock_virtio_transport.ko", "gzvm.ko", "exynos-hvm.ko",
    "ptp_kvm.ko", "vcpu_stall_detector.ko",
    "qcom_edac.ko", "tz_log*.ko",
]

REQUIRED_MODULES = [
    "ufs-qcom", "ufshcd-crypto-qti", "phy-qcom-ufs", "phy-qcom-ufs-qmp-v4-yupik",
    "pinctrl-msm", "pinctrl-yupik", "clk-qcom", "clk-rpmh", "dispcc-sc7280",
    "qcom_rpmh", "rpmh-regulator", "qcom-pdc", "arm_smmu", "spmi-pmic-arb",
    "qcom-spmi-pmic", "msm_drm", "socinfo", "qcom-pon", "pm8941-pwrkey",
    "spi-msm-geni", "i2c-msm-geni", "xiaomi_touch", "goodix_core",
    "focaltech_touch", "dwc3-msm", "phy-msm-ssusb-qmp", "phy-msm-snps-hs",
    "adsp_loader_dlkm", "cdsp-loader", "qti_pmic_glink",
    "qti_battery_charger_main", "qcom-dcvs", "bwmon", "videocc-sc7280",
    "qnoc-yupik", "msm-vidc", "qrtr", "ion_core", "msm_ion_heaps", "zram",
]

# QMI clients open AF_QIPCRTR sockets dynamically via sock_create_kern(), so
# depmod sees no symbol dependency on qrtr.ko. Ensure qrtr.ko (and its
# transports/nameservice) always load before QMI/PDR helpers and clients.
EARLY_PRIORITY = [
    "qrtr",
    "qrtr_smd",
    "qrtr_mhi",
    "ns",
]

QMI_CLIENTS = [
    "qmi_helpers", "pdr_interface", "frpc_adsprpc", "q6_pdr_dlkm", "apr_dlkm",
    "qti_pmic_glink", "icnss2", "ipam", "rmnet_core", "slim_qcom_ngd_ctrl",
    "qti_qmi_sensor", "qti_qmi_sensor_v2", "qti_qmi_cdev", "qcom_sysmon",
    "snd_usb_audio_qmi",
]

# Non-symbol DT provider/consumer ordering edges to avoid boot-time -EPROBE_DEFER spam.
SOFT_PRE_EDGES = {
    "adsp_loader_dlkm": ["qcom_q6v5_pas", "arm_smmu", "clk_rpmh", "qcom_rpmh", "smp2p"],
    "cdsp_loader": ["qcom_q6v5_pas", "arm_smmu", "clk_rpmh", "qcom_rpmh", "smp2p"],
    "dwc3_msm": ["phy_generic", "phy_msm_snps_hs", "phy_msm_ssusb_qmp", "ucsi_qti_glink"],
    "msm_vidc": ["videocc_sc7280", "arm_smmu", "icc_bcm_voter"],
    "ufs_qcom": ["phy_qcom_ufs", "phy_qcom_ufs_qmp_v4_yupik", "qcom_rpmh", "icc_bcm_voter"],
    "memlat": ["qcom_dcvs"],
    "tx_macro_dlkm": ["pinctrl_lpi_dlkm", "pinctrl_wcd_dlkm"],
    "rx_macro_dlkm": ["pinctrl_lpi_dlkm", "pinctrl_wcd_dlkm"],
    "va_macro_dlkm": ["pinctrl_lpi_dlkm", "pinctrl_wcd_dlkm"],
}


def canon(name):
    base = os.path.basename(name)
    if base.endswith(".ko"):
        base = base[:-3]
    return base.replace("-", "_")


def matches_any(mod, patterns):
    c = canon(mod)
    return any(fnmatch.fnmatch(mod, pat) or fnmatch.fnmatch(c, canon(pat))
               for pat in patterns)


def parse_dep(dep_path):
    deps = {}
    with open(dep_path) as fh:
        for line in fh:
            line = line.strip()
            if not line or ":" not in line:
                continue
            mod, rest = line.split(":", 1)
            deps[os.path.basename(mod)] = [os.path.basename(d) for d in rest.split()]
    return deps


def parse_softdep(softdep_path, by_canon):
    pre = {}
    if not os.path.exists(softdep_path):
        return pre
    with open(softdep_path) as fh:
        for line in fh:
            words = line.split("#", 1)[0].split()
            if len(words) < 3 or words[0] != "softdep" or canon(words[1]) not in by_canon:
                continue
            mod = by_canon[canon(words[1])]
            mode = None
            for tok in words[2:]:
                if tok in ("pre:", "post:"):
                    mode = tok
                elif canon(tok) in by_canon:
                    dep = by_canon[canon(tok)]
                    if mode == "pre:":
                        pre.setdefault(mod, []).append(dep)
                    elif mode == "post:":
                        pre.setdefault(dep, []).append(mod)
    return pre


def transitive_dependents(roots, deps, all_mods):
    drop = set(roots)
    changed = True
    while changed:
        changed = False
        for m in all_mods:
            if m not in drop and any(d in drop for d in deps.get(m, [])):
                drop.add(m)
                changed = True
    return drop


def hard_reaches(src, dst, deps):
    seen = set()
    stack = list(deps.get(src, []))
    while stack:
        cur = stack.pop()
        if cur == dst:
            return True
        if cur not in seen:
            seen.add(cur)
            stack.extend(deps.get(cur, []))
    return False


def topo_sort(mods, deps, pre, by_canon):
    order = []
    state = {}

    def visit(m):
        st = state.get(m, 0)
        if st == 2:
            return
        if st == 1:
            sys.exit(f"Dependency cycle involving {m}")
        state[m] = 1
        for d in deps.get(m, []):
            if d in mods:
                visit(d)
        for d in pre.get(m, []):
            if d in mods and state.get(d, 0) == 0 and not hard_reaches(d, m, deps):
                visit(d)
        state[m] = 2
        order.append(m)

    for early in EARLY_PRIORITY:
        ko = by_canon.get(canon(early))
        if ko and ko in mods:
            visit(ko)

    for m in sorted(mods):
        visit(m)
    return order


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", required=True, help="Flat depmod module directory")
    ap.add_argument("--out", required=True, help="Output directory for selected modules")
    ap.add_argument("--builtin", help="Optional modules.builtin file")
    args = ap.parse_args()

    deps = parse_dep(os.path.join(args.dir, "modules.dep"))
    all_kos = sorted(f for f in os.listdir(args.dir) if f.endswith(".ko"))
    for ko in all_kos:
        deps.setdefault(ko, [])

    by_canon = {canon(ko): ko for ko in all_kos}
    raw_pre = parse_softdep(os.path.join(args.dir, "modules.softdep"), by_canon)

    graph = {ko: set(deps.get(ko, [])) for ko in all_kos}
    pre = {}

    def add_soft_edge(src, dst):
        if not src or not dst or src == dst or dst in graph.get(src, ()):
            return
        if hard_reaches(dst, src, graph):
            return
        graph.setdefault(src, set()).add(dst)
        pre.setdefault(src, []).append(dst)

    for src, dsts in raw_pre.items():
        for dst in dsts:
            add_soft_edge(src, dst)

    qrtr_ko = by_canon.get("qrtr")
    if qrtr_ko:
        for cl in QMI_CLIENTS:
            add_soft_edge(by_canon.get(canon(cl)), qrtr_ko)

    for consumer, providers in SOFT_PRE_EDGES.items():
        cko = by_canon.get(canon(consumer))
        if not cko:
            continue
        for prov in providers:
            add_soft_edge(cko, by_canon.get(canon(prov)))

    hard_roots = {ko for ko in all_kos if matches_any(ko, HARD_EXCLUDE)}
    forbidden = transitive_dependents(hard_roots, deps, all_kos)

    autoload = {ko for ko in all_kos
                if ko not in forbidden
                and not matches_any(ko, SOFT_EXCLUDE)
                and not matches_any(ko, ONDEMAND_MODULES)}

    ondemand = {ko for ko in all_kos
                if ko not in forbidden and matches_any(ko, ONDEMAND_MODULES)}

    # Pull in hard dependencies of autoload modules unless forbidden
    changed = True
    while changed:
        changed = False
        for ko in list(autoload):
            for d in deps.get(ko, []):
                if d in forbidden:
                    autoload.discard(ko)
                    changed = True
                    break
                if d not in autoload:
                    autoload.add(d)
                    changed = True

    # Ensure hard dependencies of on-demand modules are also shipped
    shipped = set(autoload) | set(ondemand)
    changed = True
    while changed:
        changed = False
        for ko in list(shipped):
            for d in deps.get(ko, []):
                if d in forbidden:
                    shipped.discard(ko)
                    changed = True
                    break
                if d not in shipped:
                    shipped.add(d)
                    changed = True

    builtins = set()
    if args.builtin and os.path.exists(args.builtin):
        with open(args.builtin) as fh:
            builtins = {canon(line.strip()) for line in fh if line.strip()}

    kept_canon = {canon(ko) for ko in autoload} | builtins
    missing_req = [r for r in REQUIRED_MODULES if canon(r) not in kept_canon]
    if missing_req:
        sys.exit("Missing required first-stage modules: " + ", ".join(missing_req))

    ordered = topo_sort(autoload, deps, pre, by_canon)

    if qrtr_ko and qrtr_ko in ordered:
        qidx = ordered.index(qrtr_ko)
        for cl in QMI_CLIENTS:
            cko = by_canon.get(canon(cl))
            if cko and cko in ordered and ordered.index(cko) < qidx:
                sys.exit(f"Load-order error: {cko} precedes {qrtr_ko}")

    os.makedirs(args.out, exist_ok=True)
    for ko in sorted(shipped):
        shutil.copy2(os.path.join(args.dir, ko), os.path.join(args.out, ko))

    body = "\n".join(ordered) + "\n"
    for lst in ("modules.load", "modules.load.recovery", "modules.load.charger"):
        with open(os.path.join(args.out, lst), "w") as fh:
            fh.write(body)

    print(
        f"Shipped {len(shipped)} vendor_boot modules "
        f"({len(ordered)} in modules.load, {len(shipped - autoload)} on-demand, "
        f"excluded {len(all_kos) - len(shipped)})."
    )


if __name__ == "__main__":
    main()
