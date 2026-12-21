#!/usr/bin/env bash
# OPPO Pad Mini (OPD2515) — Pure Read-Only Prerequisite & Readiness Checker
#
# Safety guarantee: 100% READ-ONLY. Never flashes, erases, formats, or writes
# to any device partition, GPT sector, or system setting.
set -uo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PASS_CNT=0
WARN_CNT=0
FAIL_CNT=0
DATA_GIB=306
DATA_GIB_EXPLICIT=0
SEED_FILE=""

usage() {
    cat <<'EOF'
Usage: bash scripts/check_prereqs.sh [options]

Options:
  --data-gib N   Check p16 unixnu capacity against a custom N GiB Data seed
                 (3..1024, e.g. 96 or 128 for 256 GB models; default: 306).
  --seed FILE    Auto-read Data seed size & verify UUID from a DBRDISK1 .dbr
                 (or .dbr.zst) file.
  -h, --help     Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --data-gib)
            [[ $# -ge 2 ]] || { echo "ERROR: --data-gib requires an integer" >&2; exit 2; }
            DATA_GIB="$2"; DATA_GIB_EXPLICIT=1; shift 2 ;;
        --seed)
            [[ $# -ge 2 ]] || { echo "ERROR: --seed requires a file path" >&2; exit 2; }
            SEED_FILE="$2"; DATA_GIB_EXPLICIT=1; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "ERROR: unknown option: $1" >&2; usage; exit 2 ;;
    esac
done

if [[ -n "$SEED_FILE" ]]; then
    if [[ ! -f "$SEED_FILE" ]]; then
        echo "ERROR: Seed file not found: $SEED_FILE" >&2
        exit 2
    fi
    DATA_GIB=$(python3 - "$SEED_FILE" <<'PY'
import pathlib, shutil, struct, subprocess, sys
p = pathlib.Path(sys.argv[1])
if p.suffix == ".zst" or p.read_bytes()[:4] == b"\x28\xb5\x2f\xfd":
    if not shutil.which("zstd"):
        sys.exit("ERROR: zstd is required to inspect .dbr.zst")
    data = subprocess.run(["zstd", "-d", "-c", "-q", str(p)], capture_output=True).stdout[:32]
else:
    data = p.read_bytes()[:32]
if len(data) < 32 or data[:8] != b"DBRDISK1":
    sys.exit("ERROR: invalid DBRDISK1 seed header")
print(struct.unpack_from("<Q", data, 16)[0] // (1024**3))
PY
    )
fi

if ! [[ "$DATA_GIB" =~ ^[0-9]+$ ]] || [[ "$DATA_GIB" -lt 3 || "$DATA_GIB" -gt 1024 ]]; then
    echo "ERROR: --data-gib must be an integer between 3 and 1024 (got: $DATA_GIB)" >&2
    exit 2
fi

ok()   { printf "  \033[1;32m[PASS]\033[0m %s\n" "$1"; PASS_CNT=$((PASS_CNT + 1)); }
warn() { printf "  \033[1;33m[WARN]\033[0m %s\n" "$1"; WARN_CNT=$((WARN_CNT + 1)); }
fail() { printf "  \033[1;31m[FAIL]\033[0m %s\n" "$1"; FAIL_CNT=$((FAIL_CNT + 1)); }
info() { printf "  \033[1;36m[INFO]\033[0m %s\n" "$1"; }

run_with_timeout() {
    local sec="$1"; shift
    if command -v timeout >/dev/null 2>&1; then
        timeout "${sec}" "$@"
    elif command -v gtimeout >/dev/null 2>&1; then
        gtimeout "${sec}" "$@"
    else
        python3 -c '
import subprocess, sys
t = float(sys.argv[1])
try:
    p = subprocess.run(sys.argv[2:], timeout=t)
    sys.exit(p.returncode)
except subprocess.TimeoutExpired:
    sys.exit(124)
' "$sec" "$@"
    fi
}

echo "========================================================================"
echo "  OPPO Pad Mini (OPD2515) macOS 27.3 — 只读前置条件体检 (Read-Only)"
echo "========================================================================"

echo ""
echo "[1/3] 宿主机工具与发布文件校验"
for bin in zstd fastboot python3; do
    if command -v "$bin" >/dev/null 2>&1; then
        ok "已安装 ${bin}: $(command -v "$bin")"
    else
        fail "缺少必需工具 ${bin}（macOS 可运行: brew install zstd android-platform-tools）"
    fi
done

if command -v adb >/dev/null 2>&1; then
    ok "已安装 adb: $(command -v adb)（用于 Android 侧体检与脱线双系统部署）"
else
    warn "未检测到 adb（仅内存尝鲜 fastboot boot 非必需；部署脱线双系统时需要安装 android-platform-tools）"
fi

if command -v mcopy >/dev/null 2>&1; then
    ok "已安装 mtools (mcopy)（脱线双系统一键展开 FAT32 Payloads）"
else
    info "未安装 mtools（macOS 宿主机可直接用 hdiutil attach 挂载，无需强制安装）"
fi

if [[ -f "${REPO_DIR}/releases/SHA256SUMS.txt" ]]; then
    if (cd "${REPO_DIR}/releases" && shasum -a 256 -c SHA256SUMS.txt >/dev/null 2>&1 || sha256sum -c SHA256SUMS.txt >/dev/null 2>&1); then
        ok "releases/ 开源 EFI、随行套件与许可证清单 SHA-256 校验 100% 通过"
    else
        fail "releases/SHA256SUMS.txt 校验失败，请重新拉取仓库或检查文件完整性"
    fi
else
    fail "缺少 releases/SHA256SUMS.txt"
fi

if [[ -f "${REPO_DIR}/out/opd2515-stage6b.img" ]]; then
    ok "检测到本地构建启动镜像: out/opd2515-stage6b.img"
else
    info "未检测到本地构建的 out/opd2515-stage6b.img（如尚未本地编译，请按 docs/BUILD_FROM_SOURCE.md 构建，或使用 boot_macos.sh --image 指定已有本地镜像）"
fi

if [[ -n "$SEED_FILE" ]]; then
    if python3 - "$SEED_FILE" "${REPO_DIR}/scripts" <<'PY' >/dev/null 2>&1
import pathlib, sys, tempfile
sys.path.insert(0, sys.argv[2])
import patch_bootimg_args as p
with tempfile.TemporaryDirectory() as td:
    plain = p.materialize_seed(pathlib.Path(sys.argv[1]), pathlib.Path(td))
    p.inspect_dbr(plain)
PY
    then
        ok "自定义种子校验通过: $(basename "$SEED_FILE") (${DATA_GIB} GiB, UUID 匹配)"
    else
        fail "自定义种子校验失败: $SEED_FILE（请确认是合法 DBRDISK1 且 UUID 为 5D3CFD95-EC1B-400C-9CB9-58D9ADC72197）"
    fi
elif [[ "$DATA_GIB_EXPLICIT" -eq 1 ]]; then
    info "已指定自定义目标 Data 容量: ${DATA_GIB} GiB"
fi

echo ""
echo "[2/3] 实机连接状态探测（只读，不阻塞）"
DETECTED_MODE="none"

# 2A. Check Fastboot
if command -v fastboot >/dev/null 2>&1; then
    FB_DEVS=$(run_with_timeout 4 fastboot devices 2>/dev/null | awk 'NF >= 2 {print $0}' || true)
    if [[ -n "$FB_DEVS" ]]; then
        DETECTED_MODE="fastboot"
        ok "检测到 Fastboot 设备: ${FB_DEVS}"
        FB_PROD=$(run_with_timeout 4 fastboot getvar product 2>&1 | awk -F': ' '/product:/ {print $2; exit}' | tr -d '\r' || true)
        FB_UNLOCK=$(run_with_timeout 4 fastboot getvar unlocked 2>&1 | awk -F': ' '/unlocked:/ {print $2; exit}' | tr -d '\r' || true)
        if [[ "$FB_PROD" == "canoe" ]]; then
            ok "Fastboot product = canoe（确认为 GBL/SuperFb Fastboot，支持直接 fastboot boot！）"
        elif [[ -n "$FB_PROD" ]]; then
            fail "Fastboot product = '${FB_PROD}'（疑似原厂 ABL Fastboot 或非 OPD2515 设备！请确认已部署 GBL 并用「电源键 + 音量上键」进入 GBL Fastboot）"
        else
            warn "无法读取 fastboot product，请确认数据线连接稳定且处于 GBL Fastboot"
        fi
        if [[ "$FB_UNLOCK" == "yes" ]]; then
            ok "Bootloader 解锁状态: unlocked = yes"
        elif [[ -n "$FB_UNLOCK" ]]; then
            fail "Bootloader 状态 unlocked = ${FB_UNLOCK}（必须先解锁 Bootloader）"
        else
            info "GBL Fastboot 未返回 unlocked 字段（通常 GBL 环境已处于解锁态）"
        fi
    fi
fi

# 2B. Check Android ADB (if not in fastboot)
if [[ "$DETECTED_MODE" == "none" ]] && command -v adb >/dev/null 2>&1; then
    ADB_DEVS=$(run_with_timeout 4 adb devices 2>/dev/null | awk 'NR>1 && $2=="device" {print $1}' || true)
    if [[ -n "$ADB_DEVS" ]]; then
        DETECTED_MODE="adb"
        ok "检测到 Android ADB 设备: ${ADB_DEVS}"
        MODEL=$(adb shell getprop ro.product.model 2>/dev/null | tr -d '\r' || true)
        DEVICE=$(adb shell getprop ro.product.device 2>/dev/null | tr -d '\r' || true)
        BUILD=$(adb shell getprop ro.build.display.id 2>/dev/null | tr -d '\r' || true)
        LOCKED=$(adb shell getprop ro.boot.flash.locked 2>/dev/null | tr -d '\r' || true)
        SOC=$(adb shell getprop ro.board.platform 2>/dev/null | tr -d '\r' || true)
        info "机型信息: model=${MODEL:-?} device=${DEVICE:-?} platform=${SOC:-?} build=${BUILD:-?}"

        if [[ "$MODEL" == *"OPD2515"* || "$DEVICE" == *"OP6548L1"* || "$DEVICE" == *"OPD2515"* ]]; then
            ok "机型核验通过：确认为 OPPO Pad Mini (OPD2515 / OP6548L1)"
        elif [[ "$MODEL" == *"OPD2516"* || "$DEVICE" == *"OPD2516"* ]]; then
            fail "检测到 OPPO Pad Mini 柔光版/衍生型号 '${MODEL:-?}' (${DEVICE:-?})！当前镜像仅实机验证 OPD2515，暂未确认 OPD2516 面板/硬件差异，请勿盲目引导并欢迎在 GitHub Issue 回传 getprop 以便补充适配。"
        else
            fail "机型不匹配（当前: model=${MODEL:-?} device=${DEVICE:-?}）！本镜像仅实机适配 OPPO Pad Mini (OPD2515)，严禁在其他机型上盲目引导！"
        fi

        if [[ "$LOCKED" == "0" ]]; then
            ok "Bootloader 已解锁 (ro.boot.flash.locked=0)"
        else
            fail "Bootloader 尚未解锁 (ro.boot.flash.locked=${LOCKED:-unknown})，必须先解锁 Bootloader"
        fi

        # Optional pure read-only root inspection
        if adb shell su -c "id" 2>/dev/null | grep -q "uid=0"; then
            ok "Root 权限可用（仅执行只读分区与 efisp 检查）"
            EFISP_LS=$(adb shell su -c "ls /mnt/vendor/persist/efisp/BOOTENTRIES 2>/dev/null" 2>/dev/null | tr -d '\r' || true)
            if [[ -n "$EFISP_LS" ]]; then
                ok "检测到 GBL/SuperFb 配置: /mnt/vendor/persist/efisp/BOOTENTRIES"
                ENTRIES=$(adb shell su -c "cat /mnt/vendor/persist/efisp/BOOTENTRIES 2>/dev/null" 2>/dev/null | tr -d '\r' || true)
                if echo "$ENTRIES" | grep -q "UniXNU.efi"; then
                    ok "BOOTENTRIES 已接入 macOS 27.3 (UniXNU.efi) 脱线双系统菜单项"
                else
                    info "BOOTENTRIES 尚未添加 macOS 27.3 项（可先用 fastboot boot 尝鲜，或按 docs/DUALBOOT_GUIDE.md 接入双系统）"
                fi
            else
                warn "未在 /mnt/vendor/persist/efisp/ 检测到 GBL/SuperFb BOOTENTRIES，请先确认 GBL 引导环境已就绪"
            fi

            SDA_BYTES=$(adb shell su -c "blockdev --getsize64 /dev/block/sda 2>/dev/null" 2>/dev/null | tr -d '\r' || true)
            if [[ "$SDA_BYTES" =~ ^[0-9]+$ ]]; then
                SDA_GIB=$(python3 -c "print(f'{int(${SDA_BYTES}) / (1024**3):.1f}')" 2>/dev/null || echo "?")
                info "UFS LUN0 (/dev/block/sda) 总容量: ${SDA_GIB} GiB（当前目标 Data 种子: ${DATA_GIB} GiB）"
            fi

            P16=$(adb shell su -c "ls -l /dev/block/by-name/unixnu 2>/dev/null" 2>/dev/null | tr -d '\r' || true)
            if [[ -n "$P16" ]]; then
                ok "检测到 macOS 系统分区 unixnu: ${P16}"
                P16_BYTES=$(adb shell su -c "blockdev --getsize64 /dev/block/by-name/unixnu 2>/dev/null" 2>/dev/null | tr -d '\r' || true)
                if [[ "$P16_BYTES" =~ ^[0-9]+$ ]]; then
                    read -r P16_GIB MIN_BYTES MIN_GIB MAX_FIT_GIB <<< "$(python3 - "$P16_BYTES" "$DATA_GIB" <<'PY'
import sys
p16 = int(sys.argv[1])
d = int(sys.argv[2])
GIB = 1024**3
def need(gib):
    pages = gib * GIB // 4096
    bb = (pages + 32767) // 32768
    return 20 * GIB + (1 + bb + pages) * 4096 + 1 * GIB
min_b = 351124025344 if d == 306 else need(d)
fit = 0
for g in range(1024, 2, -1):
    if need(g) <= p16:
        fit = g
        break
print(f"{p16 / GIB:.2f} {min_b} {min_b / GIB:.3f} {fit}")
PY
                    )"
                    if [[ "$P16_BYTES" -ge "$MIN_BYTES" ]]; then
                        ok "unixnu 容量充足: ${P16_GIB} GiB（满足 20 GiB 根区 + ${DATA_GIB} GiB 持久化 Data + 1 GiB 尾部护栏）"
                    elif [[ "$DATA_GIB_EXPLICIT" -eq 0 && "$MAX_FIT_GIB" -ge 3 ]]; then
                        fail "unixnu 容量为 ${P16_GIB} GiB，不足以容纳默认 306 GiB 种子（需 >= 327.01 GiB）"
                        info "若你使用的是 256 GB 机型或自定义分区，当前 unixnu 最大可容纳约 ${MAX_FIT_GIB} GiB Data 种子："
                        info "  体检: bash scripts/check_prereqs.sh --data-gib ${MAX_FIT_GIB}  (或 --seed data-${MAX_FIT_GIB}g.dbr.zst)"
                        info "  启动: bash scripts/boot_macos.sh --seed data-<N>g.dbr.zst [--init-data]"
                        info "  详见: docs/FIRST_TIME_INSTALL.md（256 GB 机型说明）"
                    else
                        fail "unixnu 容量仅 ${P16_GIB} GiB（${DATA_GIB} GiB 种子要求 >= ${MIN_GIB} GiB / 建议 $((DATA_GIB + 22)) GiB；详见 docs/FIRST_TIME_INSTALL.md）"
                    fi
                fi
                ROOT_MAGIC=$(adb shell su -c "dd if=/dev/block/by-name/unixnu bs=8 count=1 2>/dev/null | tr -cd 'A-Za-z0-9'" 2>/dev/null | tr -d '\r' || true)
                if [[ "$ROOT_MAGIC" == "SHNGROOT" ]]; then
                    ok "unixnu 前端已写入 SHNGROOT v2 macOS 27.3 根系统镜像"
                else
                    fail "unixnu 前端未检测到 SHNGROOT 镜像（当前魔数: '${ROOT_MAGIC:-empty}'）！请先按 docs/FIRST_TIME_INSTALL.md 第 4 步用 scripts/build_shngroot.py 构建并写入 16.4 GiB macOS 根镜像"
                fi
                # Offset 20 GiB = 5,242,880 * 4096 B blocks
                DATA_MAGIC=$(adb shell su -c "dd if=/dev/block/by-name/unixnu bs=4096 skip=5242880 count=1 2>/dev/null | head -c 8 | tr -cd 'A-Za-z0-9'" 2>/dev/null | tr -d '\r' || true)
                if [[ "$DATA_MAGIC" == "SHNGDATA" ]]; then
                    if [[ "$DATA_GIB_EXPLICIT" -eq 1 ]]; then
                        ok "unixnu 中段持久化 Data 卷 (SHNGDATA) 已初始化，日常请运行 bash scripts/boot_macos.sh --seed <你的${DATA_GIB}G种子>"
                    else
                        ok "unixnu 中段 306 GiB 持久化 Data 卷 (SHNGDATA) 已初始化，日常可直接运行 bash scripts/boot_macos.sh"
                    fi
                else
                    if [[ "$DATA_GIB_EXPLICIT" -eq 1 ]]; then
                        warn "unixnu 中段 SHNGDATA 尚未初始化（首次全新装机正常现象）：首次进入 GBL Fastboot 时请运行一次 bash scripts/boot_macos.sh --seed <你的${DATA_GIB}G种子> --init-data"
                    else
                        warn "unixnu 中段 SHNGDATA 尚未初始化（首次全新装机正常现象）：首次进入 GBL Fastboot 时请运行一次 bash scripts/boot_macos.sh --init-data"
                    fi
                fi
            else
                fail "未检测到 /dev/block/by-name/unixnu 分区！单靠 184 MiB boot.img 无法启动 macOS，请先按 docs/FIRST_TIME_INSTALL.md 完成分区与 16.4 GiB SHNGROOT 写入"
            fi

            P17=$(adb shell su -c "ls -l /dev/block/by-name/unixnu_esp 2>/dev/null" 2>/dev/null | tr -d '\r' || true)
            if [[ -n "$P17" ]]; then
                ok "检测到脱线双系统分区 unixnu_esp: ${P17}"
            else
                info "尚未创建 p17 unixnu_esp（内存 fastboot boot 不需要；脱线双系统请按 docs/DUALBOOT_GUIDE.md 创建 0700 FAT32 分区）"
            fi
        else
            warn "未检测到 ADB Root 权限（无法自动检查 unixnu/efisp 分区；如仅测试 fastboot boot，请重启至 GBL Fastboot 后重跑本脚本）"
        fi
    fi
fi

# 2C. Check if already running macOS (USB-C CDC-ACM serial)
if [[ "$DETECTED_MODE" == "none" ]]; then
    if ls /dev/cu.usbmodemOPD2515* >/dev/null 2>&1; then
        DETECTED_MODE="macos"
        ok "检测到平板已处于原生 macOS 运行态: $(ls /dev/cu.usbmodemOPD2515* | head -n 1)"
        info "可用 python3 scripts/usb_console.py 查看实时串口，或输入 reboot gbl 0 按键切入 GBL Fastboot"
    fi
fi

if [[ "$DETECTED_MODE" == "none" ]]; then
    warn "当前未检测到连接的 OPD2515 设备（Fastboot / ADB / macOS 串口均未在线）"
    info "请用支持数据的 USB-C 线连接平板："
    info "  - 检查 Android 分区与解锁状态：开机并开启 USB 调试（ADB）"
    info "  - 进入 GBL Fastboot（仅支持 GBL，不支持原厂 Android Fastboot）："
    info "    1) 关机后先按住「音量上键」再按「电源键」，看到 'Entering Boot Menu' 松手等 3 秒"
    info "    2) 在 'Boot Menu' 中音量键选 'Enter Fastboot' 按电源键，待显示 'FASTBOOT MODE' 后重跑本脚本"
fi

echo ""
echo "[3/3] 体检结果汇总"
echo "------------------------------------------------------------------------"
printf "  PASS: %d  |  WARN: %d  |  FAIL: %d\n" "$PASS_CNT" "$WARN_CNT" "$FAIL_CNT"
echo "------------------------------------------------------------------------"
if [[ "$FAIL_CNT" -gt 0 ]]; then
    echo "  结论：存在未满足的硬性前置条件（FAIL），请先解决上述 [FAIL] 项后再执行引导！"
    exit 1
elif [[ "$DETECTED_MODE" == "fastboot" ]]; then
    if [[ -n "$SEED_FILE" ]]; then
        echo "  结论：前置条件已满足！可直接运行：bash scripts/boot_macos.sh --seed \"$SEED_FILE\""
    else
        echo "  结论：前置条件已满足！可直接运行：bash scripts/boot_macos.sh"
    fi
    exit 0
elif [[ "$DETECTED_MODE" == "macos" ]]; then
    echo "  结论：平板已在运行 macOS 27.3，无需重复引导。"
    exit 0
else
    echo "  结论：宿主机环境与镜像校验正常。请按上述提示连接设备或进入 GBL Fastboot 后执行 bash scripts/boot_macos.sh。"
    exit 0
fi
