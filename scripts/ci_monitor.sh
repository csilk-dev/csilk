#!/usr/bin/env bash
# =============================================================================
# csilk CI 持续监控脚本
# 用途：在本地运行 Pre-commit Gates 的关键子集，用于持续监控 CI 健康状态
# 设计：幂等、可重复、失败时返回非零退出码，适合 cron/systemd 定时调用
# =============================================================================
set -uo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

# 颜色输出
RED='\033[0;31m'; GREEN='\033[0;32m'; YELLOW='\033[1;33m'; NC='\033[0m'

PASS_COUNT=0
FAIL_COUNT=0
WARN_COUNT=0

log_pass() { echo -e "${GREEN}[PASS]${NC} $*"; ((PASS_COUNT++)) || true; }
log_fail() { echo -e "${RED}[FAIL]${NC} $*"; ((FAIL_COUNT++)) || true; }
log_warn() { echo -e "${YELLOW}[WARN]${NC} $*"; ((WARN_COUNT++)) || true; }
log_info() { echo -e "    $*"; }

echo "============================================================"
echo "csilk CI 监控 - $(date '+%Y-%m-%d %H:%M:%S')"
echo "仓库: $REPO_ROOT"
echo "分支: $(git rev-parse --abbrev-ref HEAD 2>/dev/null || echo unknown)"
echo "提交: $(git log --oneline -1 2>/dev/null || echo unknown)"
echo "============================================================"

# ---------------------------------------------------------------------------
# 1. 工作区干净检查
# ---------------------------------------------------------------------------
if [ -z "$(git status --short 2>/dev/null)" ]; then
    log_pass "工作区干净（无未提交修改）"
else
    log_warn "工作区有未提交修改"
    git status --short | while read -r line; do log_info "$line"; done
fi

# ---------------------------------------------------------------------------
# 2. 构建目录存在性
# ---------------------------------------------------------------------------
for bd in build_core build_full; do
    if [ -d "$bd" ]; then
        log_pass "构建目录存在: $bd"
    else
        log_fail "构建目录缺失: $bd (需先 cmake -B $bd -S .)"
    fi
done

# ---------------------------------------------------------------------------
# 3. 单元测试（排除集成测试）
# ---------------------------------------------------------------------------
run_unit_tests() {
    local build_dir="$1"
    local label="$2"
    if [ ! -d "$build_dir" ]; then
        log_warn "跳过 $label（构建目录 $build_dir 不存在）"
        return
    fi
    local result
    result=$(ctest --test-dir "$build_dir" -E test_integration --timeout 30 2>&1)
    local exit_code=$?
    local passed failed total
    passed=$(echo "$result" | grep -oE '[0-9]+ tests passed' | grep -oE '[0-9]+' || echo 0)
    failed=$(echo "$result" | grep -oE '[0-9]+ tests failed' | grep -oE '[0-9]+' || echo 0)
    total=$(echo "$result" | grep -oE 'out of [0-9]+' | grep -oE '[0-9]+' || echo 0)

    if [ "$exit_code" -eq 0 ] && [ "${failed:-0}" -eq 0 ]; then
        log_pass "$label 单元测试: ${passed:-0}/${total:-0} 通过"
    else
        log_fail "$label 单元测试: ${failed:-0} 个失败"
        echo "$result" | grep -iE 'FAILED|Failed|aborted' | head -10 | while read -r line; do log_info "$line"; done
    fi
}

run_unit_tests build_core "build_core (Core-Only)"
run_unit_tests build_full "build_full (Stable)"

# ---------------------------------------------------------------------------
# 4. 集成测试（快速子集）
# ---------------------------------------------------------------------------
run_integration_tests() {
    local build_dir="$1"
    if [ ! -d "$build_dir" ]; then
        log_warn "跳过集成测试（构建目录 $build_dir 不存在）"
        return
    fi
    local result
    result=$(ctest --test-dir "$build_dir" -R test_integration --timeout 30 2>&1)
    local exit_code=$?
    if [ "$exit_code" -eq 0 ]; then
        log_pass "$build_dir 集成测试通过"
    else
        log_fail "$build_dir 集成测试失败"
        echo "$result" | grep -iE 'FAILED|Failed|aborted' | head -5 | while read -r line; do log_info "$line"; done
    fi
}

run_integration_tests build_core
run_integration_tests build_full

# ---------------------------------------------------------------------------
# 5. Web Core 零依赖检查（禁止 sqlite / curl）
# ---------------------------------------------------------------------------
if ldd build_core/libcsilk.so 2>/dev/null | grep -qiE "sqlite|curl"; then
    log_fail "Web Core 检测到禁止依赖: sqlite 或 curl"
else
    log_pass "Web Core 零 sqlite/curl 依赖（符合 T1 要求）"
fi

# ---------------------------------------------------------------------------
# 6. 同步原语检查（禁止原生 pthread_* / uv_* 在跨后端代码中）
# ---------------------------------------------------------------------------
if [ -x scripts/check_sync_primitives.sh ]; then
    if scripts/check_sync_primitives.sh >/dev/null 2>&1; then
        log_pass "同步原语检查通过（无原生 pthread/uv）"
    else
        log_fail "同步原语检查失败（发现原生 pthread_* 或 uv_*）"
        scripts/check_sync_primitives.sh 2>&1 | head -10 | while read -r line; do log_info "$line"; done
    fi
else
    log_warn "scripts/check_sync_primitives.sh 不存在，跳过"
fi

# ---------------------------------------------------------------------------
# 7. 版本同步检查
# ---------------------------------------------------------------------------
if [ -x scripts/check_version_sync.sh ]; then
    if scripts/check_version_sync.sh >/dev/null 2>&1; then
        log_pass "版本同步检查通过"
    else
        log_fail "版本同步检查失败"
        scripts/check_version_sync.sh 2>&1 | head -5 | while read -r line; do log_info "$line"; done
    fi
else
    log_warn "scripts/check_version_sync.sh 不存在，跳过"
fi

# ---------------------------------------------------------------------------
# 8. 模块清单检查
# ---------------------------------------------------------------------------
if [ -x scripts/check_module_manifest.sh ]; then
    if scripts/check_module_manifest.sh >/dev/null 2>&1; then
        log_pass "模块清单检查通过"
    else
        log_fail "模块清单检查失败"
        scripts/check_module_manifest.sh 2>&1 | head -5 | while read -r line; do log_info "$line"; done
    fi
else
    log_warn "scripts/check_module_manifest.sh 不存在，跳过"
fi

# ---------------------------------------------------------------------------
# 9. 文档路径检查
# ---------------------------------------------------------------------------
if [ -x scripts/check_docs_paths.py ]; then
    if python3 scripts/check_docs_paths.py >/dev/null 2>&1; then
        log_pass "文档路径检查通过"
    else
        log_fail "文档路径检查失败"
        python3 scripts/check_docs_paths.py 2>&1 | head -5 | while read -r line; do log_info "$line"; done
    fi
else
    log_warn "scripts/check_docs_paths.py 不存在，跳过"
fi

# ---------------------------------------------------------------------------
# 汇总
# ---------------------------------------------------------------------------
echo "============================================================"
echo "监控汇总: ${PASS_COUNT} 通过, ${FAIL_COUNT} 失败, ${WARN_COUNT} 警告"
echo "时间: $(date '+%Y-%m-%d %H:%M:%S')"
echo "============================================================"

if [ "$FAIL_COUNT" -gt 0 ]; then
    exit 1
fi
exit 0