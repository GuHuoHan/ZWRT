#!/usr/bin/env python3
"""
ZWRT 编译前容量校验

用法:
    python3 .github/check-capacity.py --manifest .github/build-plugins.json

原理:
    1. 从 manifest 读取每机型的存储容量 (device_storage) 与各插件分组体积估算
       (group_size_estimate_mib)。
    2. 对每个机型按 device_profiles 选档，累加分团体积估算 = 固件 rootfs 估算。
    3. 可用空间 = 存储容量 x 可用系数 (扣掉 UBI/元数据/双槽冗余)。
    4. 估算 > 可用空间 => 报错退出 (非 0)，阻断编译。

输出同时是更新日志开头的"档位分配列表"。
"""

import argparse
import json
import sys

# 可用系数：固件实际可写入空间 / 标称存储
# - UBI 机型：UBI 需留卷标/预留块/坏块管理，约 0.82
# - 双槽机型：每槽独立，rootfs 只需装进一个槽，约 0.92
# - 内嵌 SquashFS 单 slot 机型：约 0.80
USABLE_RATIO = {
    "default": 0.82,
    "zte_zxslc-sr1010": 0.92,
    "zte_zxslc-sr1010-max": 0.92,
    "zte-xgpon-onu-zxboot": 0.80,
}

# 安全余量：估算值本身的误差 + 运行时日志/配置区
SAFETY_MARGIN_MIB = 4.0


def log(msg):
    print(msg, file=sys.stderr)


def profile_size(manifest, groups, profile, luci_app_count):
    """估算某档位的 rootfs 体积 (MiB)。"""
    sizes = manifest.get("group_size_estimate_mib", {})
    total = 0.0
    for g in groups.get(profile, []):
        total += float(sizes.get(g, 1.0))
    # 完整 LuCI 分组里每个 luci-app 还有额外体积，按实测均值补
    if "luci-full" in groups.get(profile, []):
        total += max(0, luci_app_count - 153) * 0.25
    return total


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--manifest", required=True)
    ap.add_argument("--luci-app-count", type=int, default=153)
    ap.add_argument("--json-out", default="")
    args = ap.parse_args()

    with open(args.manifest, "r", encoding="utf-8") as fh:
        m = json.load(fh)

    groups = m.get("profiles", {})
    devs = m.get("device_profiles", {})
    storage = m.get("device_storage", {})
    sim_devices = m.get("sim_devices", [])

    rows = []
    problems = []

    for device, profile in sorted(devs.items()):
        st = storage.get(device)
        if not st:
            problems.append(f"{device}: manifest 缺少 device_storage 容量信息")
            continue
        total_mib = float(st["mib"])
        ratio = USABLE_RATIO.get(device, USABLE_RATIO["default"])
        usable = total_mib * ratio - SAFETY_MARGIN_MIB
        need = profile_size(m, groups, profile, args.luci_app_count)
        ok = need <= usable
        if not ok:
            problems.append(
                f"{device} ({profile}): 估算 {need:.1f} MiB > 可用 {usable:.1f} MiB "
                f"(标称 {total_mib:.0f} MiB x {ratio})"
            )
        rows.append({
            "device": device,
            "profile": profile,
            "storage_mib": total_mib,
            "usable_mib": round(usable, 1),
            "need_mib": round(need, 1),
            "free_mib": round(usable - need, 1),
            "ok": ok,
            "note": st.get("note", ""),
        })

    # sim 档附加机型
    for device in sim_devices:
        profile = "sim"
        st = storage.get(device)
        if not st:
            continue
        total_mib = float(st["mib"])
        ratio = USABLE_RATIO.get(device, USABLE_RATIO["default"])
        usable = total_mib * ratio - SAFETY_MARGIN_MIB
        need = profile_size(m, groups, profile, args.luci_app_count)
        ok = need <= usable
        if not ok:
            problems.append(
                f"{device} (sim 附加档): 估算 {need:.1f} MiB > 可用 {usable:.1f} MiB"
            )
        rows.append({
            "device": device,
            "profile": "sim",
            "storage_mib": total_mib,
            "usable_mib": round(usable, 1),
            "need_mib": round(need, 1),
            "free_mib": round(usable - need, 1),
            "ok": ok,
            "note": st.get("note", "") + " / sim 附加档",
        })

    lines = []
    lines.append("| 机型 | 档位 | 标称存储 | 可用空间 | 估算体积 | 余量 | 校验 |")
    lines.append("|---|---|---|---|---|---|---|")
    for r in rows:
        lines.append(
            f"| {r['device']} | {r['profile']} | {r['storage_mib']:.0f} MiB | "
            f"{r['usable_mib']:.1f} MiB | {r['need_mib']:.1f} MiB | "
            f"{r['free_mib']:.1f} MiB | {'OK' if r['ok'] else 'FAIL'} |"
        )
    table = "\n".join(lines)

    log("[check-capacity] 容量校验结果：")
    for r in rows:
        log(f"  {'OK  ' if r['ok'] else 'FAIL'} {r['device']:<28} {r['profile']:<5} "
            f"需 {r['need_mib']:>6.1f} MiB / 可用 {r['usable_mib']:>6.1f} MiB")
    if problems:
        log("[check-capacity] 校验未通过：")
        for p in problems:
            log(f"  - {p}")
    else:
        log("[check-capacity] 全部机型容量满足要求")

    if args.json_out:
        with open(args.json_out, "w", encoding="utf-8") as fh:
            json.dump({"rows": rows, "problems": problems, "table": table},
                      fh, ensure_ascii=False, indent=2)

    print(table)
    if problems:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
