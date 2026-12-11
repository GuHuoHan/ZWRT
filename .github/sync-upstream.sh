#!/usr/bin/env bash
# ZWRT 编译前同步上游校验
#
# 上游仓库: fxfall/ZWRT (本仓库 GuHuoHan/ZWRT 是它的 fork)
#
# 两级校验：
#   1) master 必须已包含上游 fxfall/ZWRT 的最新提交
#      —— 否则编出来的固件用的是旧源码
#   2) ci/build-all 必须包含 master 的最新提交
#      —— 否则构建分支落后，编出来的固件也是旧的
#
# 用法：
#   .github/sync-upstream.sh              # 校验，落后则退出码 1
#   .github/sync-upstream.sh --soft       # 只报告，不阻断
#   .github/sync-upstream.sh --sync       # 拉取上游并合并进本地 master（不推送）
set -uo pipefail

REMOTE=${REMOTE:-origin}
UPSTREAM=${UPSTREAM:-upstream}
UPSTREAM_URL=${UPSTREAM_URL:-https://github.com/fxfall/ZWRT.git}
MODE=${1:-}

echo "[sync-upstream] 拉取 $REMOTE/master ..."
if ! git fetch "$REMOTE" master --prune; then
  echo "[sync-upstream] 警告: 无法连接远端（网络受限），跳过同步校验，不阻断编译"
  exit 0
fi

# ---------------------------------------------------------------------------
# 第一步：拉取上游 fxfall/ZWRT，检查本仓库 master 是否已包含上游最新提交
# ---------------------------------------------------------------------------
if git remote get-url "$UPSTREAM" >/dev/null 2>&1; then
  echo "[sync-upstream] 拉取上游 $UPSTREAM ($UPSTREAM_URL) ..."
  if git fetch "$UPSTREAM" master --prune 2>/dev/null; then
    UP_SHA=$(git rev-parse "$UPSTREAM/master" 2>/dev/null || echo "")
    if [ -n "$UP_SHA" ]; then
      if git merge-base --is-ancestor "$UP_SHA" "$REMOTE/master" 2>/dev/null; then
        echo "[sync-upstream] OK: $REMOTE/master 已包含上游全部提交 ($(git log -1 --format='%h %s' "$UP_SHA"))"
      else
        echo "[sync-upstream] 上游 fxfall/ZWRT 有未同步的提交："
        git log --oneline "$REMOTE/master..$UP_SHA" | sed 's/^/  上游新增: /'
        if [ "$MODE" = "--sync" ]; then
          echo "[sync-upstream] --sync 模式：合并上游到本地 master ..."
          git merge "$UP_SHA" --no-edit
          echo "[sync-upstream] 合并完成（未推送，请自行 git push $REMOTE master）"
        elif [ "$MODE" = "--soft" ]; then
          echo "[sync-upstream] --soft 模式，仅报告不阻断"
        else
          echo "[sync-upstream] 请先执行： .github/sync-upstream.sh --sync"
          exit 1
        fi
      fi
    fi
  else
    echo "[sync-upstream] 警告: 无法连接上游仓库，跳过上游检查"
  fi
else
  echo "[sync-upstream] 提示: 未配置 $UPSTREAM remote，可用 git remote add $UPSTREAM $UPSTREAM_URL 添加"
fi

# ---------------------------------------------------------------------------
# 第二步：检查当前分支是否包含 master 最新提交
# ---------------------------------------------------------------------------
if git merge-base --is-ancestor "$REMOTE/master" HEAD; then
  echo "[sync-upstream] OK: HEAD 已包含 $REMOTE/master 全部提交"
  git log -1 --format='[sync-upstream] 上游基线: %h %s' "$REMOTE/master"
  exit 0
fi

echo "[sync-upstream] 落后上游 master："
git log --oneline HEAD.."$REMOTE/master" | sed 's/^/  上游新增: /'
git log --oneline "$REMOTE/master"..HEAD | sed 's/^/  本地独有: /'

if [ "$MODE" = "--sync" ]; then
  echo "[sync-upstream] 执行 rebase 到 $REMOTE/master ..."
  git rebase "$REMOTE/master"
  echo "[sync-upstream] rebase 完成，检查后推送"
  exit 0
fi

if [ "$MODE" = "--soft" ]; then
  echo "[sync-upstream] --soft 模式，仅报告不阻断"
  exit 0
fi

echo "[sync-upstream] 请先执行： .github/sync-upstream.sh --sync"
exit 1
