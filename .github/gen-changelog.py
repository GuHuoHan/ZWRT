#!/usr/bin/env python3
"""生成中文更新日志（Release changelog）。

commit message 来自上游（英文），本脚本做两件事：

1. 若存在 `.github/changelog/zh.md`，把它作为「本次要点」放在最前面
   （人工撰写的中文说明，质量最高，优先采用）；
2. 把 commit subject 解析成中文条目：
   scope → 中文模块名，动词 → 中文动词，技术名词保留英文原文
   （中文技术文档的通行写法，避免逐词替换破坏语法）。

同时保留英文原始提交记录放在折叠区，便于核对。

用法:
    python3 .github/gen-changelog.py --profile-table FILE --output changelog.md
    python3 .github/gen-changelog.py --prev-tag fw-all-20260101-0000-1 --output changelog.md
"""

import argparse
import os
import re
import subprocess
import sys

# ---------------------------------------------------------------- 模块名中文化
SCOPE_ZH = {
    'zte': 'ZTE',
    'zte-pon': 'ZTE PON',
    'zte-core': 'ZTE 核心',
    'zte-pon-tools': 'ZTE PON 工具',
    'zte-sqm': 'ZTE SQM',
    'zte-iptv-msd': 'ZTE IPTV MSD',
    'zte-iptv': 'ZTE IPTV',
    'zte-mtwifi': 'ZTE MTWiFi',
    'zte-mtwifi-support': 'ZTE MTWiFi 支持',
    'zte-mt7916-mtwifi': 'ZTE MT7916 MTWiFi',
    'zte-npu': 'ZTE NPU',
    'npu': 'ZTE NPU',
    'pon-onus': 'PON ONU',
    'zx279133': 'ZX279133',
    'zx279133-np': 'ZX279133 NPU',
    'zx279132': 'ZX279132',
    'luci-app-zte-pon': 'LuCI ZTE PON',
    'luci-app-zte-sqm': 'LuCI ZTE SQM',
    'luci-app-zte-iptv': 'LuCI ZTE IPTV',
    'luci-app-zte-core': 'LuCI ZTE 核心',
    'luci-app-prism': 'LuCI Prism',
    'luci-app-zte-pon-tools': 'LuCI ZTE PON 工具',
    'luci-theme-design': 'LuCI 主题设计',
    'luci-app-opkg': 'LuCI 应用管理',
    'ppp': 'PPP',
    'kernel-modules': '内核模块',
    'kernel': '内核',
    'docs': '文档',
    'readme': '说明文档',
    'ci': 'CI 流程',
    'config': '配置',
    'makefile': 'Makefile',
    'package': '软件包',
    'target': 'target 目录',
    'scripts': '脚本',
    'net': '网络',
    'firewall': '防火墙',
    'system': '系统',
    'base-files': '基础文件',
}

# ---------------------------------------------------------------- 动词中文化
# 只收「放在句首当谓语」的动词：中文替换后语法依然成立
VERBS = [
    ('add support for', '新增对 {X} 的支持'),
    ('support for', '支持 {X}'),
    ('harden', '加固'),
    ('refactor', '重构'),
    ('rewrite', '重写'),
    ('rework', '重做'),
    ('optimize', '优化'),
    ('improve', '改进'),
    ('introduce', '引入'),
    ('implement', '实现'),
    ('introduces', '引入'),
    ('adds', '新增'),
    ('add', '新增'),
    ('enables', '启用'),
    ('enable', '启用'),
    ('disables', '禁用'),
    ('disable', '禁用'),
    ('remove', '移除'),
    ('removes', '移除'),
    ('drop', '移除'),
    ('drops', '移除'),
    ('delete', '删除'),
    ('rename', '重命名'),
    ('renames', '重命名'),
    ('replace', '替换'),
    ('replaces', '替换'),
    ('unify', '统一'),
    ('unifies', '统一'),
    ('isolate', '隔离'),
    ('isolates', '隔离'),
    ('decouple', '解耦'),
    ('split', '拆分'),
    ('merge', '合并'),
    ('update', '更新'),
    ('updates', '更新'),
    ('bump', '升级版本号'),
    ('bumps', '升级版本号'),
    ('seed', '预置'),
    ('seeds', '预置'),
    ('default', '默认设为'),
    ('skip', '跳过'),
    ('skips', '跳过'),
    ('require', '要求'),
    ('requires', '要求'),
    ('keep', '保留'),
    ('keeps', '保留'),
    ('preserve', '保留'),
    ('reserve', '预留'),
    ('reserves', '预留'),
    ('refine', '优化'),
    ('refines', '优化'),
    ('highlight', '高亮'),
    ('align', '对齐'),
    ('document', '补充文档'),
    ('documents', '补充文档'),
    ('fix', '修复'),
    ('fixes', '修复'),
    ('fixed', '修复'),
    ('repair', '修复'),
    ('prevent', '避免'),
    ('prevents', '避免'),
    ('avoid', '避免'),
    ('avoids', '避免'),
    ('reduce', '降低'),
    ('reduces', '降低'),
    ('cut', '削减'),
    ('simplify', '简化'),
    ('simplifies', '简化'),
    ('sync', '同步'),
    ('apply', '应用'),
    ('applies', '应用'),
    ('use', '使用'),
    ('uses', '使用'),
    ('set', '设置'),
    ('sets', '设置'),
    ('make', '调整'),
    ('allow', '允许'),
    ('allows', '允许'),
    ('move', '迁移'),
    ('clean', '清理'),
    ('tweak', '微调'),
    ('guard', '防护'),
    ('block', '拦截'),
    ('expose', '暴露'),
    ('report', '上报'),
    ('migrate', '迁移'),
    ('convert', '转换'),
    ('select', '选择'),
    ('selects', '选择'),
    ('rename to', '重命名为'),
]

# ---------------------------------------------------------------- 技术名词短语
# 只收「整块替换后中文依然通顺」的多词术语；
# 单个通用词（runtime / log / status ...）保持英文，避免破坏句法。
PHRASES = [
    ('stack overflow', '栈溢出'),
    ('memory leak', '内存泄漏'),
    ('null pointer', '空指针'),
    ('race condition', '竞态条件'),
    ('use-after-free', '释放后使用'),
    ('segfault', '段错误'),
    ('out of memory', '内存耗尽'),
    ('bootloader', '引导程序'),
    ('boot log', '启动日志'),
    ('factory image', '工厂固件'),
    ('factory firmware', '工厂固件'),
    ('sysupgrade', '升级固件'),
    ('partition table', '分区表'),
    ('firmware image', '固件镜像'),
    ('firmware', '固件'),
    ('kernel module', '内核模块'),
    ('kernel', '内核'),
    ('software package', '软件包'),
    ('package', '软件包'),
    ('build system', '构建系统'),
    ('shared memory', '共享内存'),
    ('memory layout', '内存布局'),
    ('memory', '内存'),
    ('stack', '栈'),
    ('heap', '堆'),
    ('partition', '分区'),
    ('hardware', '硬件'),
    ('community board', '社区通用板'),
    ('support as', '支持，作为'),
    ('drop-in', '通用'),
    ('board', '板型'),
    ('device', '设备'),
    ('storage', '存储'),
    ('capacity', '容量'),
    ('profile', '配置档'),
    ('config', '配置'),
    ('feature', '特性'),
    ('option', '选项'),
    ('variant', '变体'),
    ('runtime drop', '运行时掉线'),
    ('wedge', '卡死'),
    ('discovery', '探测'),
    ('reregister', '重注册'),
    ('reply', '应答'),
    ('flags', '标志位'),
    ('keepalive', '保活'),
    ('sizing', '体积计算'),
    ('latency', '延迟'),
    ('overhead', '开销'),
    ('title', '标题'),
    ('aliases', '别名'),
    ('indicator', '指示灯'),
    ('panel', '前面板'),
    ('gpio-leds', 'GPIO 指示灯'),
    ('gpio leds', 'GPIO 指示灯'),
    ('front-panel', '前面板'),
    ('missing', '缺失的'),
    ('custom_only', 'custom_only'),
    ('schema', '结构定义'),
    ('schemas', '结构定义'),
    ('probe', '探测'),
    ('probes', '探测'),
    ('caldata', '校准数据'),
    ('interfaces', '接口'),
    ('interface', '接口'),
    ('semantic severities', '语义化严重级别'),
    ('dataplane', '数据面'),
    ('zero-copy', '零拷贝'),
    ('hybrid', '混合'),
    ('coalescing', '合并'),
    ('multi-frame', '多帧'),
    ('polling', '轮询'),
    ('atomic', '原子'),
    ('hardcoded', '硬编码'),
    ('false positives', '误报'),
    ('severities', '严重级别'),
    ('status/load', '状态与负载'),
    ('save & apply', '保存并应用'),
    ('save and apply', '保存并应用'),
    ('outbound', '出站'),
    ('binding', '绑定'),
    ('rp_filter', 'rp_filter'),
    ('extended', '扩展'),
    ('response', '响应'),
    ('layouts', '结构'),
    ('framing', '帧格式'),
    ('auth', '认证'),
    ('extended opcode', '扩展操作码'),
    ('release', '发布'),
    ('changelog', '更新日志'),
    ('documentation', '文档'),
    ('docs', '文档'),
    ('readme', '说明文档'),
    ('ethernet', '以太网'),
    ('network', '网络'),
    ('switch', '交换芯片'),
    ('bridge', '网桥'),
    ('firewall', '防火墙'),
    ('vlan', 'VLAN'),
    ('mtu', 'MTU'),
    ('nat', 'NAT'),
    ('dns', 'DNS'),
    ('ipv6', 'IPv6'),
    ('ipv4', 'IPv4'),
    ('tcp', 'TCP'),
    ('udp', 'UDP'),
    ('gso', 'GSO'),
    ('irq', '中断'),
    ('dma', 'DMA'),
    ('checksum', '校验和'),
    ('crc32', 'CRC32'),
    ('throughput', '吞吐'),
    ('latency', '延迟'),
    ('performance', '性能'),
    ('scheduler', '调度器'),
    ('cpu', 'CPU'),
    ('soc', 'SoC'),
    ('pcie', 'PCIe'),
    ('spi', 'SPI'),
    ('uart', 'UART'),
    ('i2c', 'I²C'),
    ('gpio', 'GPIO'),
    ('indicator', '指示灯'),
    ('button', '按键'),
    ('wi-fi', 'Wi-Fi'),
    ('wifi', 'Wi-Fi'),
    ('mt76', 'mt76'),
    ('mt7916', 'MT7916'),
    ('mt7975', 'MT7975'),
    ('mtwifi', 'mtwifi'),
    ('npu', 'NPU'),
    ('offload', '卸载'),
    ('pon', 'PON'),
    ('epon', 'EPON'),
    ('gpon', 'GPON'),
    ('omci', 'OMCI'),
    ('oam', 'OAM'),
    ('tr069', 'TR-069'),
    ('wan', 'WAN'),
    ('lan', 'LAN'),
    ('igmp', 'IGMP'),
    ('iptv', 'IPTV'),
    ('qos', 'QoS'),
    ('sqm', 'SQM'),
    ('vpn', 'VPN'),
    ('tproxy', 'TPROXY'),
    ('tun', 'TUN'),
    ('mihomo', 'Mihomo'),
    ('syslog', 'syslog'),
    ('log level', '日志级别'),
    ('ui', '界面'),
    ('theme', '主题'),
    ('modal', '弹窗'),
    ('dark mode', '深色模式'),
    ('responsive', '响应式'),
    ('dashboard', '面板'),
    ('plugin', '插件'),
    ('luci app', 'LuCI 应用'),
    ('preset', '预设'),
    ('quick-bind', '快速绑定'),
    ('api', '接口'),
    ('backend', '后端'),
    ('frontend', '前端'),
    ('script', '脚本'),
    ('tool', '工具'),
    ('command', '命令'),
    ('option list', '选项列表'),
]

# ---------------------------------------------------------------- 分类规则
CAT_RULES = [
    ('新增与支持', ['add support', 'add ', 'support ', 'introduce', 'implement',
                    'enable ', 'drop-in', 'community board']),
    ('问题修复', ['fix', 'repair', 'prevent', 'avoid', 'resolve', 'correct',
                  'regression', 'broken', 'bug']),
    ('性能与重构', ['optimize', 'improve', 'refactor', 'rework', 'speed',
                    'latency', 'reduce', 'cut ', 'simplify', 'performance',
                    'throughput']),
    ('稳定性加固', ['harden', 'security', 'guard', 'strict', 'atomic', 'race',
                    'overflow', 'leak', 'crash', 'sanitiz', 'hardcoded']),
]


def esc(s):
    return re.escape(s)


def build_phrase_regex():
    items = sorted(PHRASES, key=lambda x: -len(x[0]))
    alt = '|'.join(esc(k) for k, _ in items)
    return (re.compile(r'(?<![A-Za-z0-9_])(' + alt + r')(?![A-Za-z0-9_])',
                       re.IGNORECASE),
            {k.lower(): v for k, v in items})


PHRASE_RE, PHRASE_MAP = build_phrase_regex()


def translate_scope(scope):
    parts = []
    for p in re.split(r'[,\s]+', scope.strip()):
        if not p:
            continue
        key = p.lower()
        if key in SCOPE_ZH:
            parts.append(SCOPE_ZH[key])
        elif key.startswith('luci-app-'):
            parts.append('LuCI 应用 ' + key[len('luci-app-'):])
        else:
            parts.append(p)
    return '、'.join(parts)


def split_clauses(body):
    """保留为一个整体，不切句 —— 切句会打乱英文并列结构。"""
    return [body.strip()] if body.strip() else []


def translate_clause(clause):
    """翻译整个描述：句首动词 → 中文，技术名词短语 → 中文，其余保留英文。

    实现要点：先把含连字符 / 斜杠的标识符（如 10G-EPON、zx279133-np）保护成
    占位符，避免中英混排加空格时被拆成 "10G- EPON"。
    """
    protected = []

    def _protect(m):
        word = m.group(0)
        # 词典里能整词翻译的，不保护（否则永远译不到）
        if word.lower() in PHRASE_MAP:
            return word
        protected.append(word)
        return f'\ue000{len(protected) - 1}\ue001'

    out = re.sub(r'[A-Za-z0-9_]+(?:[-/][A-Za-z0-9_]+)+', _protect, clause)
    low = out.lower()

    # 句首动词
    for en, zh in VERBS:
        if low.startswith(en.lower() + ' '):
            rest = out[len(en):].strip()
            # 英文句子的冠词在中文里不需要：fix the X → 修复 X
            rest = re.sub(r'^(the|a|an)\s+', '', rest, flags=re.IGNORECASE)
            if '{X}' in zh:
                zh = zh.replace('{X}', rest)
                rest = ''
            out = (zh + ' ' + rest).strip()
            break
    else:
        # 句首是名词性动词短语（make X, ...)：也替换首个 make
        m = re.match(r'^(make|use|apply|support|add)\b', out, re.IGNORECASE)
        if m:
            zh = dict((k.lower(), v) for k, v in VERBS).get(m.group(1).lower())
            if zh:
                out = zh + out[m.end():]

    # 并列连接词 → 中文（先做，后面才能识别「与 fix」这种句中动词）
    out = re.sub(r'\s+and\s+', ' 与 ', out)
    out = re.sub(r'\s+or\s+', ' 或 ', out)

    # 句中动词：逐词扫描，前一个词是连接词/逗号时才替换
    # （用 lookbehind 在多字节中文标点上容易踩坑，改用分词遍历更稳）
    VERB_MAP = dict((k.lower(), v) for k, v in VERBS)
    MID_VERB_SET = {
        'fix', 'fixes', 'fixed', 'add', 'adds', 'remove', 'removes',
        'enable', 'disables', 'disable', 'harden', 'reserve', 'keep',
        'use', 'set', 'select', 'seed', 'document', 'unify', 'unifies',
        'rename', 'refine', 'require', 'skip', 'move', 'replace',
        'introduce', 'bump', 'improve', 'optimize', 'make', 'apply',
        'support', 'highlight', 'decouple', 'isolate', 'guard', 'block',
        'expose',
    }
    tokens = out.split(' ')
    out_t = []
    for i, tok in enumerate(tokens):
        bare = tok.strip('(),;').lower()
        prev_raw = tokens[i - 1] if i > 0 else ''
        # 前一个词以连接词/逗号结尾 → 认为当前词处于「并列/分句开头」
        at_clause_start = (
            i == 0
            or prev_raw.endswith(('与', '或', ',', '，', '、'))
            or prev_raw.strip('(),;').lower() in ('and', 'or')
        )
        if bare in MID_VERB_SET and at_clause_start:
            out_t.append(VERB_MAP.get(bare, bare))
        else:
            out_t.append(tok)
    out = ' '.join(out_t)

    # 技术名词短语
    # 中文译词与原词之间不留空格（译词本身已是完整词组）
    out = PHRASE_RE.sub(lambda m: ' ' + PHRASE_MAP[m.group(1).lower()] + ' '
                        if not re.search(r'[一-鿿]', PHRASE_MAP[m.group(1).lower()])
                        else PHRASE_MAP[m.group(1).lower()], out)
    out = re.sub(r'\s{2,}', ' ', out)
    out = re.sub(r'(?<=[一-鿿])\s+(?=[一-鿿])', '', out)

    # 中西文之间加空格（中文技术文档通行排版），但避免重复空格
    # 注意：不要在连字符 / 斜杠两侧加空格，否则 10G-EPON 会被拆成 10G- EPON
    # 占位符 \ue000N\ue001 视作西文块的一部分，不参与空格计算
    out = re.sub(r'(?<=[一-鿿])\s+(?=[A-Za-z0-9\ue000])', ' ', out)
    out = re.sub(r'(?<=[A-Za-z0-9\ue001])\s+(?=[一-鿿])', ' ', out)
    out = re.sub(r'  +', ' ', out)
    # 修回被拆开的连字符 / 斜杠（10G-EPON 不能变成 10G- EPON）
    out = re.sub(r'(?<=[A-Za-z0-9])[ ]*-[ ]*(?=[A-Za-z0-9])', '-', out)
    out = re.sub(r'(?<=[A-Za-z0-9])[ ]*/[ ]*(?=[A-Za-z0-9])', '/', out)
    # 中文标点前后不留空格
    out = re.sub(r'\s+([，、。：；）])', r'\1', out)
    out = re.sub(r'([（])\s+', r'\1', out)

    # 英文逗号 → 中文逗号
    out = re.sub(r',\s*', '，', out)

    out = re.sub(r'\s+', ' ', out).strip()
    out = out.rstrip(' ,;，')

    # 还原被保护的标识符
    out = re.sub(r'\ue000(\d+)\ue001',
                 lambda m: protected[int(m.group(1))], out)
    return out


def translate_body(body):
    return ' '.join(translate_clause(c) for c in split_clauses(body)).strip()


VERSION_RE = re.compile(r'\((?:\d+\.\d+[\w.\-]*|Refs #\d+|#\d+)\)\s*$')


def split_subject(subject):
    """'scope: body (1.0.0-r3)' → (scope, body, version)

    兼容 'zte: f7005mv3: add ...' 这种嵌套 scope：
    逐段往左找，直到剩下的不是合法 scope 列表为止。
    """
    ver = ''
    m = VERSION_RE.search(subject)
    if m:
        ver = m.group(0).strip()[1:-1].strip()
        subject = subject[:m.start()].strip()

    scope = ''
    body = subject
    rest = subject
    while ':' in rest:
        head, tail = rest.split(':', 1)
        head = head.strip()
        if re.fullmatch(r'[A-Za-z0-9_.\-]+(\s*,\s*[A-Za-z0-9_.\-]+)*', head):
            scope = f'{scope}, {head}' if scope else head
            rest = tail.strip()
        else:
            break
    if scope:
        body = rest
    return scope, body, ver


def zh_version(ver):
    if not ver:
        return ''
    if ver.startswith('Refs'):
        return f'（{ver}）'
    if ver.startswith('#'):
        return f'（PR #{ver[1:]}）'
    return f'（{ver}）'


def categorize(subject):
    low = subject.lower()
    for name, rules in CAT_RULES:
        for r in rules:
            if r in low:
                return name
    return '其它变更'


def extract_notes(text):
    """从人工撰写文件里提取正文：跳过一级标题、引用说明块和 HTML 注释，
    只保留列表项与普通段落。"""
    lines = []
    in_quote = False
    for raw in text.splitlines():
        line = raw.rstrip()
        s = line.strip()
        if s.startswith('<!--'):
            in_quote = not s.endswith('-->') if s != '<!--' else True
            continue
        if in_quote:
            if s.endswith('-->'):
                in_quote = False
            continue
        if s.startswith('>'):
            continue
        if s.startswith('#'):
            # 一级标题：跳过标题本身，但「## xxx」这类子标题可保留
            if not s.startswith('## '):
                continue
        if not s:
            lines.append('')
            continue
        lines.append(line)
    # 去掉首尾空行
    while lines and not lines[0].strip():
        lines.pop(0)
    while lines and not lines[-1].strip():
        lines.pop()
    return '\n'.join(lines)


def profile_overview():
    """生成「本固件插件清单」章节（放在更新日志末尾）。

    数据来自 .github/build-plugins.json —— 与 CI 实际编译内容同源，
    改了插件清单，这里会自动跟着变。
    """
    import json

    path = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                        'build-plugins.json')
    if not os.path.isfile(path):
        return []
    try:
        cfg = json.load(open(path, encoding='utf-8'))
    except Exception:
        return []

    profiles = cfg.get('profiles', {})
    groups = cfg.get('groups', {})
    if not profiles:
        return []

    out = ['## 本固件插件清单', '']
    out.append('与编译配置完全同源（build-plugins.json），逐组列出本固件直装的插件：')
    out.append('')
    for p, plist in profiles.items():
        if len(profiles) > 1:
            out.append(f'**{p} 配置**')
            out.append('')
        for g in plist:
            info = groups.get(g, {})
            pkgs = info.get('packages', [])
            desc = info.get('desc', g)
            pkg_text = '、'.join(pkgs) if pkgs else ''
            out.append(f'- **{desc}**' + (f'：`{pkg_text}`' if pkg_text else ''))
        out.append('')
    return out


def upstream_defaults():
    """生成「上游机型默认包含的组件」章节（放在插件清单之后）。

    解析上游 target/linux/zte/zx279133/target.mk 的 DEFAULT_PACKAGES：
    这些组件是上游 ZX279133 SoC 级默认定义（NPU 卸载 / 隧道 fastpath /
    硬件加密配套），不属于 build-plugins.json 的插件清单所选，但也会
    出现在固件里。为避免“清单里没有的组件是哪来的”疑问，此处自动列出。
    已被插件清单选中的包（如 zx-sec-ctl）会去重不重复展示。
    """
    import json

    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    mk_path = os.path.join(root, 'target', 'linux', 'zte', 'zx279133',
                           'target.mk')
    if not os.path.isfile(mk_path):
        return []
    pkgs = []
    in_block = False
    with open(mk_path, encoding='utf-8', errors='replace') as f:
        for raw in f:
            line = raw.strip()
            if not in_block:
                if line.startswith('DEFAULT_PACKAGES'):
                    in_block = True
                continue
            if line.startswith('#') or not line:
                continue
            if line.endswith('\\'):
                pkgs.append(line[:-1].strip())
            else:
                if line:
                    pkgs.append(line)
                break
    pkgs = [p for p in pkgs if p]
    if not pkgs:
        return []

    # 去掉插件清单已选中的包，避免重复罗列
    manifest_path = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                 'build-plugins.json')
    selected = set()
    try:
        cfg = json.load(open(manifest_path, encoding='utf-8'))
        for g in cfg.get('groups', {}).values():
            selected.update(g.get('packages', []))
    except Exception:
        pass

    kmods = sorted(p for p in pkgs if p.startswith('kmod-')
                   and p not in selected)
    tools = sorted(p for p in pkgs if not p.startswith('kmod-')
                   and p not in selected)

    out = ['## 上游默认包含的组件（非本清单所选）', '']
    out.append('以下为上游机型定义（target.mk DEFAULT_PACKAGES）随 SoC 固件'
               '默认装入的组件，主要是 NPU 硬件卸载与隧道 fastpath 配套，'
               '不在上面的插件清单内，但也随固件提供：')
    out.append('')
    if tools:
        out.append('- **用户可见组件**：`' + '、'.join(tools) + '`')
    if kmods:
        out.append(f'- **内核模块（{len(kmods)} 个）**：`' + '、'.join(kmods)
                   + '`')
    out.append('- 其中 WireGuard（luci-proto-wireguard / wireguard-tools /'
               ' kmod-wireguard）为上游 NPU 隧道 fastpath 统一支持的一部分，'
               '在 LuCI「网络 → 接口 → 添加新接口」中即可创建 WireGuard 隧道')
    out.append('')
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--prev-tag', default='')
    ap.add_argument('--profile-table', default='')
    ap.add_argument('--output', default='changelog.md')
    ap.add_argument('--notes', default='',
                    help='人工撰写的中文要点文件路径')
    ap.add_argument('--limit', type=int, default=60)
    args = ap.parse_args()

    # 读取 commit 列表
    if args.prev_tag:
        cmd = ['git', 'log', f'{args.prev_tag}..HEAD', '--pretty=format:%H%x1f%s',
               '--', 'package/', 'target/', '.github/']
    else:
        cmd = ['git', 'log', f'-{args.limit}', '--pretty=format:%H%x1f%s',
               '--', 'package/', 'target/', '.github/']
    p = subprocess.run(cmd, capture_output=True, text=True)
    commits = []
    for line in p.stdout.splitlines():
        if not line.strip():
            continue
        sha, _, subject = line.partition('\x1f')
        commits.append((sha.strip()[:9], subject.strip()))

    # 人工撰写的中文要点
    notes_path = args.notes
    if not notes_path:
        cand = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                            'changelog', 'zh.md')
        notes_path = cand if os.path.isfile(cand) else ''
    notes = ''
    if notes_path and os.path.isfile(notes_path):
        notes = extract_notes(open(notes_path, encoding='utf-8').read())

    # 分组
    groups = {}
    order = []
    for sha, subject in commits:
        scope, body, ver = split_subject(subject)
        cat = categorize(subject)
        if cat not in groups:
            groups[cat] = []
            order.append(cat)
        zh_scope = translate_scope(scope) if scope else ''
        zh_body = translate_body(body).strip()
        line = f'- {zh_scope}：{zh_body}{zh_version(ver)}' if zh_scope \
            else f'- {zh_body}{zh_version(ver)}'
        groups[cat].append((line, subject, sha))

    out = []
    # 人工撰写的「本次要点」（changelog/zh.md）放在最前面；
    # 为空则跳过，只显示自动生成的分类清单。
    if notes.strip():
        out.append('## 本次要点')
        out.append('')
        out.append(notes.strip())
        out.append('')
    out.append('## 详细更新内容')
    out.append('')
    if not commits:
        out.append('本次无源码变更。')
    else:
        out.append(f'共 {len(commits)} 条提交，按类别整理如下：')
        out.append('')
        for cat in order:
            items = groups[cat]
            out.append(f'### {cat}（{len(items)} 项）')
            out.append('')
            for line, en, sha in items:
                out.append(line)
            out.append('')
    out.append('')

    # 不单独罗列固件文件：Release 页面已列出全部附件，更新日志只讲「改了什么」。
    # 这里用列表说明附件命名与文件类型——不用行内代码（部分渲染器会把反引号
    # 内容拆散重排，显示成"说明在前、文件名堆在末尾"的错乱样子）。
    out.append('### 固件附件说明')
    out.append('')
    out.append('- 固件以附件形式随本次发布提供，附件名格式为：firmware-机型__版本号__文件名')
    out.append('- 机型标识 = 厂商 + 型号（如 firmware-star_sg350h__…），一眼可分')
    out.append('- 版本号 = 发布日期时间（如 20261210-2343），与本次 Release 标题数字一致；下载后可据此分辨新旧固件')
    out.append('- squashfs-sysupgrade.bin —— 系统升级固件')
    out.append('- initramfs.itb —— 初始化内存盘')
    out.append('- sha256sums —— 校验文件')
    out.append('')

    out.append('<details>')
    out.append('<summary>英文原始提交记录（点击展开核对）</summary>')
    out.append('')
    for sha, subject in commits:
        out.append(f'- `{sha}` {subject}')
    out.append('')
    out.append('</details>')
    out.append('')

    # 更新日志末尾附「本固件插件清单」（用户要求）：与编译配置同源，
    # 从 build-plugins.json 自动生成。
    ov = profile_overview()
    if ov:
        out.extend(ov)
        out.append('')
    ud = upstream_defaults()
    if ud:
        out.extend(ud)
        out.append('')

    with open(args.output, 'w', encoding='utf-8') as f:
        f.write('\n'.join(out))
    print('\n'.join(out))


if __name__ == '__main__':
    sys.exit(main())
