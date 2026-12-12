#!/usr/bin/env python3
"""
ZWRT 插件-内核依赖静态校验（不修改内核与源码的前提下）

原理:
    ZTE 目标内核 (target/linux/zte/zx279133/config-7.3) 关闭了大部分可选模块。
    本项目不修改内核，因此凡是依赖这些模块的插件都必须排除，否则编译必然失败。

    本脚本做两件事:
      1. 从 package/kernel/linux/modules/*.mk 解析每个 kmod 包需要的 CONFIG
         (注意 KCONFIG 里写 "=n" 表示该模块被主动禁用，不需要，不算冲突)
      2. 与目标内核 config 里 "# CONFIG_X is not set" 求交集，得到「不可用 kmod」集合
      3. 校验 build-plugins.json 的 exclude_luci_apps 是否已覆盖所有会引入
         不可用 kmod 的 luci 应用（依赖链闭包）

用法:
    python3 .github/check-kernel-deps.py \
        --manifest .github/build-plugins.json \
        --target-config target/linux/zte/zx279133/config-7.3 \
        --luci-index /tmp/luci_apps_deps.json \
        --pkg-index /tmp/pkg_index.json

无外部索引时（--luci-index / --pkg-index 未提供或不存在），只输出
「不可用 kmod」清单并跳过闭包校验，退出码仍为 0（不阻断 CI）。
"""

import argparse
import glob
import json
import os
import re
import sys


def log(msg):
    print(f"[kernel-deps] {msg}", file=sys.stderr)


def parse_kmod_kconfig(mk_glob):
    """kmod 名 -> {CONFIG: 期望值}，值 'n' 表示主动禁用。"""
    out = {}
    for f in glob.glob(mk_glob):
        txt = open(f, encoding="utf-8", errors="replace").read()
        for m in re.finditer(r"define KernelPackage/([a-z0-9\-]+)\n(.*?)\nendef", txt, re.S):
            name, body = m.group(1), m.group(2)
            km = re.search(
                r"KCONFIG:?\s*:?=\s*(.*?)(?=\n\s*(?:DEPENDS|FILES|AUTOLOAD|define|endef)\b)",
                body, re.S)
            seg = km.group(1) if km else body[:600]
            cfgs = {}
            for cname, val in re.findall(r"CONFIG_([A-Z0-9_]+)\s*(?:=\s*([nmy]))?", seg):
                cfgs[cname] = val or "m"
            out.setdefault(name, cfgs)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--manifest", required=True)
    ap.add_argument("--target-config", default="target/linux/zte/zx279133/config-7.3")
    ap.add_argument("--modules-dir", default="package/kernel/linux/modules")
    ap.add_argument("--luci-index", default="")
    ap.add_argument("--pkg-index", default="")
    ap.add_argument("--routing-index", default="")
    ap.add_argument("--istore-index", default="",
                    help="iStore feed 依赖索引 (linkease/istore)")
    args = ap.parse_args()

    kmod_cfg = parse_kmod_kconfig(os.path.join(args.modules_dir, "*.mk"))
    tc = open(args.target_config, encoding="utf-8", errors="replace").read()
    notset = set(re.findall(r"^# CONFIG_([A-Z0-9_]+) is not set", tc, re.M))

    unusable = {}
    for name, cfgs in kmod_cfg.items():
        bad = sorted(c for c, v in cfgs.items() if v != "n" and c in notset)
        if bad:
            unusable[name] = bad
    log(f"kmod 定义 {len(kmod_cfg)} 个，其中 {len(unusable)} 个因目标内核未开启而不可用")

    with open(args.manifest, "r", encoding="utf-8") as fh:
        m = json.load(fh)
    excluded = set(m.get("exclude_luci_apps", []))

    # 有索引则做依赖闭包校验
    if args.luci_index and args.pkg_index and \
            os.path.isfile(args.luci_index) and os.path.isfile(args.pkg_index):
        apps = json.load(open(args.luci_index))
        pkg_index = json.load(open(args.pkg_index))
        # iStore feed 里的 luci 应用 (luci-app-store) 也要参与闭包校验,
        # 否则它引入的依赖不会被检查。索引文件本身保持为 luci feed 快照,
        # 这里在内存里合并, 不改动静态索引。
        if args.istore_index and os.path.isfile(args.istore_index):
            for k, v in json.load(open(args.istore_index)).items():
                if k.startswith("luci-app-"):
                    apps.setdefault(k, v)
        # routing feed (openwrt/routing) 也定义 kmod-*, 必须并入索引，
        # 否则 kmod-batman-adv -> kmod-cfg80211 这类跨 feed 依赖链会漏判。
        if args.routing_index and os.path.isfile(args.routing_index):
            for k, v in json.load(open(args.routing_index)).items():
                pkg_index.setdefault(k, v)
        # iStore feed 同样定义包 (luci-app-store / taskd / luci-lib-*),
        # 也可能带 kmod-*, 必须并入索引一并校验。
        if args.istore_index and os.path.isfile(args.istore_index):
            for k, v in json.load(open(args.istore_index)).items():
                pkg_index.setdefault(k, v)

        def deps_of(n):
            if n in apps:
                return set(apps[n]["deps"])
            if n in pkg_index:
                return set(pkg_index[n]["deps"])
            return set()

        def closure(name, seen=None, depth=0):
            if seen is None:
                seen = set()
            if name in seen or depth > 14:
                return seen
            seen.add(name)
            for d in deps_of(name):
                closure(d, seen, depth + 1)
            return seen

        uncovered = {}
        for app in sorted(apps):
            if not app.startswith("luci-app-") or app in excluded:
                continue
            # 用完整传递闭包判定，不能只看直接依赖：
            # 例如 luci-app-X -> luci-lib-Y -> kmod-foo，直接依赖里没有 kmod-foo，
            # 只查 deps_of(app) 会漏掉中间链路引入的不可用内核模块。
            cl = closure(app)
            bad = []
            for k in cl:
                key = k[5:] if k.startswith("kmod-") else k
                if k.startswith("kmod-") and key in unusable:
                    bad.append(f"{k} (需 CONFIG_{unusable[key][0]})")
            if bad:
                uncovered[app] = bad

        if uncovered:
            log("以下 luci 应用会引入不可用内核模块，必须加入 exclude_luci_apps：")
            for a, b in uncovered.items():
                log(f"  - {a}: {', '.join(b)}")
            return 1
        log(f"排除清单覆盖完整：{len(excluded)} 个排除项，无遗漏的不可用内核依赖")

        # 硬校验：外部包自带内核模块 (define KernelPackage/x) 的，其源码需与
        # 目标内核版本匹配，可能编译失败（open-app-filter 的 oaf.ko 在 7.3.7
        # 上就失败于 app_filter.c: implicit declaration of 'strncpy'）。
        # 用户要求"涉及内核和源码的插件一概不安装"，因此凡会引入外部内核
        # 模块的 luci 应用都必须排除。
        #
        # 注意：不能仅凭"是外部 kmod"就排除 —— 有些外部 kmod 编译是成功的
        # （如 kmod-macremapper）。但保守起见，凡引入外部内核模块的应用一律
        # 排除，避免源码与内核版本不匹配带来的编译不确定性。
        external_kmods = {k for k, v in pkg_index.items()
                          if isinstance(v, dict) and v.get("external_kmod")}
        # 已验证可在 ZTE target 上正常编译的外部 kmod（实测通过的），放行。
        verified = set(m.get("verified_external_kmods", []))
        blocked = external_kmods - verified
        if blocked:
            hits = {}
            for app in sorted(apps):
                if not app.startswith("luci-app-") or app in excluded:
                    continue
                bad = sorted(set(closure(app)) & blocked)
                if bad:
                    hits[app] = bad
            if hits:
                log("以下 luci 应用会拉入外部包自带内核模块（涉及内核/源码），"
                    "必须加入 exclude_luci_apps：")
                for a, b in hits.items():
                    log(f"  - {a}: {', '.join(b)}")
                return 1
            log(f"外部内核模块包检查通过（{len(blocked)} 个未验证外部 kmod，无遗漏）")
    else:
        log("未提供依赖索引 (--luci-index / --pkg-index)，跳过闭包校验")
        log("说明：SG350H 只按 build-plugins.json 明确列出的包构建，未用 @luci-all-apps 全量集合，")
        log("      exclude_luci_apps 的遗漏不会拉入任何包，故此处不阻断编译。")
        log("      如需完整闭包校验，请先用 feeds 生成 luci/pkg 依赖索引再传 --luci-index/--pkg-index。")

    # 顺带打印排除清单摘要
    log(f"当前 exclude_luci_apps 共 {len(excluded)} 项：")
    log("  " + ", ".join(sorted(excluded)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
