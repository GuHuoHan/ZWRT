#!/usr/bin/env python3
"""
生成「各档位插件清单」Markdown。

用法:
    python3 .github/gen-profile-doc.py --manifest .github/build-plugins.json --output 档位插件清单.md

用途:
    - 明确写出每一档包含哪些插件分组、每个分组包含哪些包
    - 明确写出被排除的插件及原因
    - 输出到编译产物的更新日志开头
"""

import argparse
import json
import sys


def resolve(manifest, profile):
    """展开某档位 -> 分组 -> 包列表。"""
    groups = manifest.get("groups", {})
    out = []
    for g in manifest.get("profiles", {}).get(profile, []):
        spec = groups.get(g, {})
        pkgs = []
        excluded = set(manifest.get("exclude_luci_apps", [])) | \
            set(spec.get("exclude_luci_apps", []))
        for p in spec.get("packages", []):
            if p == "@luci-all-apps":
                pkgs.append(f"@luci-all-apps (完整 LuCI 集合包，排除 {len(excluded)} 个不可用应用)")
            else:
                pkgs.append(p)
        out.append((g, spec.get("desc", ""), pkgs, excluded,
                    manifest.get("_exclude_reason", {})))
    return out


def all_profiles(manifest):
    """按 sim -> mid 顺序输出存在的档位（slim / full 档已取消）。"""
    order = ["sim", "mid"]
    have = set(manifest.get("profiles", {}))
    return [p for p in order if p in have]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--manifest", required=True)
    ap.add_argument("--output", default="")
    args = ap.parse_args()

    with open(args.manifest, "r", encoding="utf-8") as fh:
        m = json.load(fh)

    descs = m.get("profile_desc", {})
    groups_meta = m.get("groups", {})
    devs = m.get("device_profiles", {})
    storage = m.get("device_storage", {})
    sim_devs = m.get("sim_devices", [])

    L = []
    L.append("# ZWRT 固件档位插件清单")
    L.append("")
    L.append("> 本文档由 `.github/gen-profile-doc.py` 从 `.github/build-plugins.json` 自动生成，与编译配置完全一致。")
    L.append("> 每次编译前会先跑 `.github/check-capacity.py` 校验各机型容量，不满足直接失败。")
    L.append("")

    L.append("## 一、档位总览")
    L.append("")
    L.append("| 档位 | 分组数 | 直装包数 | 说明 |")
    L.append("|---|---|---|---|")
    for profile in all_profiles(m):
        gs = m.get("profiles", {}).get(profile, [])
        npkg = sum(len(groups_meta.get(g, {}).get("packages", [])) for g in gs)
        L.append(f"| **{profile}** | {len(gs)} | {npkg} | {descs.get(profile, '')} |")
    L.append("")

    L.append("## 二、每档插件明细")
    L.append("")
    global_ex = set(m.get("exclude_luci_apps", []))
    for profile in all_profiles(m):
        L.append(f"### {profile} 档")
        L.append("")
        L.append(f"> {descs.get(profile, '')}")
        L.append("")
        for g, gdesc, pkgs, excluded, reasons in resolve(m, profile):
            L.append(f"**分组 `{g}`** — {gdesc}")
            L.append("")
            for p in pkgs:
                L.append(f"- `{p}`")
            L.append("")
            group_ex = [e for e in excluded if e not in global_ex]
            if group_ex:
                L.append(f"<details><summary>该组额外排除的 {len(group_ex)} 个应用及原因</summary>")
                L.append("")
                for e in group_ex:
                    L.append(f"- `{e}` — {reasons.get(e, '未记录原因')}")
                L.append("")
                L.append("</details>")
                L.append("")
        L.append("---")
        L.append("")

    L.append("## 三、机型档位分配")
    L.append("")
    L.append("| 机型 | 档位 | 标称存储 | 说明 |")
    L.append("|---|---|---|---|")
    for dev, prof in sorted(devs.items()):
        st = storage.get(dev, {})
        L.append(f"| `{dev}` | **{prof}** | {st.get('mib', '?')} MiB | {st.get('note', '')} |")
    for dev in sim_devs:
        st = storage.get(dev, {})
        L.append(f"| `{dev}` | **sim**（附加档） | {st.get('mib', '?')} MiB | "
                 f"{st.get('note', '')}；每次编译额外产出一份 sim 档固件 |")
    L.append("")

    L.append("## 四、全局排除清单（任何档位都不安装）")
    L.append("")
    reasons = m.get("_exclude_reason", {})
    L.append(f"<details><summary>排除的 {len(global_ex)} 个应用及原因</summary>")
    L.append("")
    for e in sorted(global_ex):
        L.append(f"- `{e}` — {reasons.get(e, '未记录原因')}")
    L.append("")
    L.append("</details>")
    L.append("")

    L.append("## 五、全部分组速查")
    L.append("")
    L.append("| 分组 | 说明 | 包含包 |")
    L.append("|---|---|---|")
    for g, spec in groups_meta.items():
        pkgs = ", ".join(f"`{p}`" for p in spec.get("packages", []))
        L.append(f"| `{g}` | {spec.get('desc', '')} | {pkgs} |")
    L.append("")

    text = "\n".join(L)
    if args.output:
        with open(args.output, "w", encoding="utf-8") as fh:
            fh.write(text)
        print(f"[gen-profile-doc] 已写入 {args.output}", file=sys.stderr)
    else:
        print(text)


if __name__ == "__main__":
    main()
