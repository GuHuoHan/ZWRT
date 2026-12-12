#!/usr/bin/env python3
"""
ZWRT 固件配置生成器

读取 .github/build-plugins.json，解析出插件分组，生成 OpenWrt .config 片段。

用法:
    gen-firmware-config.py \
        --manifest .github/build-plugins.json \
        --profile sg350h \
        --device star_sg350h \
        --luci-apps-dir feeds/luci \
        --output .config

优先级:
    --packages  >  --groups  >  --profile  >  manifest.default_profile

说明:
    本项目只构建 SG350H 单机型，profile 固定为 sg350h，不存在多档位。
    --groups / --packages 仅用于临时手工调试，CI 正常构建不会使用。

特殊包名:
    @luci-all-apps   展开为 luci feed 中全部 luci-app-* (完整 LuCI)
"""

import argparse
import json
import os
import re
import sys


def log(msg):
    print(f"[gen-config] {msg}", file=sys.stderr)


def load_manifest(path):
    with open(path, "r", encoding="utf-8") as fh:
        return json.load(fh)


def enumerate_luci_apps(luci_root):
    """扫描 luci feed，返回全部 luci-app-* 包名。"""
    apps = set()
    for sub in ("applications", "contrib"):
        base = os.path.join(luci_root, sub)
        if not os.path.isdir(base):
            continue
        for entry in sorted(os.listdir(base)):
            mk = os.path.join(base, entry, "Makefile")
            if not os.path.isfile(mk):
                continue
            pkg = entry
            try:
                with open(mk, "r", encoding="utf-8", errors="replace") as fh:
                    head = fh.read(4096)
            except OSError:
                head = ""
            m = re.search(r"^PKG_NAME:?=\s*(\S+)", head, re.M)
            if m:
                pkg = m.group(1)
            if pkg.startswith("luci-app-"):
                apps.add(pkg)
    return sorted(apps)


def collect(manifest, args, luci_apps):
    groups = manifest.get("groups", {})
    profiles = manifest.get("profiles", {})
    profile = ""

    if args.groups:
        selected = [g.strip() for g in args.groups.split(",") if g.strip()]
        profile = args.profile or "custom"
        log(f"使用 --groups 指定分组: {selected}")
    elif args.profile:
        # 显式指定 profile 时优先使用, 不做机型级覆盖
        profile = args.profile
        if profile not in profiles:
            log(f"警告: profile '{profile}' 不存在，回退到 default_profile")
            profile = manifest.get("default_profile", "sg350h")
        selected = list(profiles[profile])
        log(f"使用显式 profile '{profile}' -> 分组 {selected}")
    else:
        # 未指定 profile: 按机型容量自动选择 (device_profiles > default_profile)
        overrides = manifest.get("device_profiles", {})
        profile = overrides.get(args.device) if args.device else None
        if profile:
            log(f"机型 {args.device} 自动匹配 profile '{profile}'")
        else:
            profile = manifest.get("default_profile", "sg350h")
            log(f"机型 {args.device} 无专用配置, 使用 default_profile '{profile}'")
        if profile not in profiles:
            log(f"警告: profile '{profile}' 不存在，回退到第一个可用 profile")
            profile = next(iter(profiles), "sg350h")
        selected = list(profiles[profile])
        log(f"使用 profile '{profile}' -> 分组 {selected}")

    unknown = [g for g in selected if g not in groups]
    if unknown:
        raise SystemExit(f"错误: 未知分组 {unknown}，可用分组: {list(groups)}")

    packages = []
    configs = []

    def add_pkg(name):
        if name and name not in packages:
            packages.append(name)

    for g in selected:
        spec = groups[g]
        log(f"  分组 {g}: {spec.get('desc', '')}")
        # 排除清单为全局（顶层 exclude_luci_apps），与分组内的合并生效。
        excluded = set(manifest.get("exclude_luci_apps", [])) | \
            set(spec.get("exclude_luci_apps", []))
        for pkg in spec.get("packages", []):
            if pkg == "@luci-all-apps":
                if not luci_apps:
                    log(f"    警告: 未能枚举 luci 应用，跳过 {g} 的完整 LuCI 展开")
                    continue
                picked = [a for a in luci_apps if a not in excluded]
                log(f"    展开完整 LuCI: {len(picked)} 个应用 (排除 {len(excluded)} 个)")
                for a in picked:
                    add_pkg(a)
            else:
                add_pkg(pkg)
        for c in spec.get("config", []):
            if c not in configs:
                configs.append(c)

    if args.packages:
        extra = [p.strip() for p in args.packages.split(",") if p.strip()]
        log(f"追加额外包: {extra}")
        for p in extra:
            add_pkg(p)

    return packages, configs, selected, profile


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--manifest", required=True)
    ap.add_argument("--profile", default="")
    ap.add_argument("--groups", default="")
    ap.add_argument("--packages", default="")
    ap.add_argument("--luci-apps-dir", default="")
    ap.add_argument("--device", default="")
    ap.add_argument("--output", default="")
    ap.add_argument("--profile-out", default="",
                    help="把实际生效的机型配置名写入该文件（供 CI 记录用）")
    args = ap.parse_args()

    manifest = load_manifest(args.manifest)

    luci_apps = []
    if args.luci_apps_dir:
        luci_apps = enumerate_luci_apps(args.luci_apps_dir)

    packages, configs, selected, profile = collect(manifest, args, luci_apps)

    lines = [
        "# ==== generated by .github/gen-firmware-config.py ====",
        f"# profile: {profile}",
        "# profile/groups: " + ",".join(selected),
        "CONFIG_TARGET_zte=y",
        "CONFIG_TARGET_zte_zx279133=y",
    ]
    if args.device:
        lines.append(f"CONFIG_TARGET_zte_zx279133_DEVICE_{args.device}=y")
    lines.extend(configs)
    lines.extend(f"CONFIG_PACKAGE_{p}=y" for p in packages)
    lines.append("")

    text = "\n".join(lines)
    if args.output:
        with open(args.output, "w", encoding="utf-8") as fh:
            fh.write(text)

    # 实际生效的机型配置名：CI 记录用（当前固定为 sg350h）
    if args.profile_out:
        with open(args.profile_out, "w", encoding="utf-8") as fh:
            fh.write(profile + "\n")

    log(f"共 {len(packages)} 个包, {len(configs)} 条附加配置, 机型配置: {profile}")
    print(text, end="")


if __name__ == "__main__":
    main()
