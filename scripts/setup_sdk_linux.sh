#!/usr/bin/env bash
#
# 将普中 Hi3861 OpenHarmony SDK 适配到 Linux/WSL 编译环境的一键脚本。
# 自动完成：可选 GBK 解压、补齐可执行权限与 LF 换行、修复 4 处厂商 Windows 硬编码、
# 软链挂载本项目仓库、接入 wifi-iot/app/BUILD.gn 及生成 ohos_config.json。

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
SDK_DIR="${HOME}/hi3861_hdu_iot_application"
ZIP_PATH=""
MODE="docker"

#######################################
# 打印命令行用法说明。
# Globals:
#   SDK_DIR
# Arguments:
#   None
# Outputs:
#   将帮助信息输出到 stdout。
#######################################
usage() {
  cat <<EOF
用法: $(basename "$0") [选项]

选项:
  --sdk <目录>      SDK 解压目标目录（默认: ${SDK_DIR}）
  --zip <文件>      可选，指定原始 hi3861_hdu_iot_application.zip 自动按 GBK 解压
  --mode <模式>     ohos_config.json 路径模式: docker（默认，/sdk/src）或 native（本机路径）
  -h, --help        显示本帮助
EOF
}

#######################################
# 修复厂商 SDK 中的 4 处 Windows 硬编码，使其兼容 Linux 官方 gcc_riscv32。
# Globals:
#   SDK_DIR
# Arguments:
#   None
#######################################
patch_sdk_for_linux() {
  python3 - "${SDK_DIR}" <<'PY'
import pathlib
import sys

sdk = pathlib.Path(sys.argv[1])

# 1. 修复 scons_utils.py 中硬编码的 PATH 分号分割与 .exe 后缀
p = sdk / "src/device/hisilicon/hispark_pegasus/sdk_liteos/build/scripts/scons_utils.py"
txt = p.read_text(encoding="utf-8")
old = (
    "def scons_env_param_check():\n"
    "    env_path_param = os.environ['PATH'].split(';')\n"
    "    for param in env_path_param:\n"
    "        compiler = os.path.join(param, 'riscv32-unknown-elf-gcc.exe')\n"
    "        if os.path.isfile(compiler):\n"
    "            return True\n"
    "    return False"
)
new = (
    "def scons_env_param_check():\n"
    "    exe = 'riscv32-unknown-elf-gcc.exe' if os.name == 'nt' else 'riscv32-unknown-elf-gcc'\n"
    "    for param in os.environ.get('PATH', '').split(os.pathsep):\n"
    "        if os.path.isfile(os.path.join(param, exe)):\n"
    "            return True\n"
    "    return False"
)
if old in txt:
    p.write_text(txt.replace(old, new), encoding="utf-8")

# 2. 修复 scons_env_cfg.py 中查找 libgcc.a 路径的 Windows 硬编码
p = sdk / "src/device/hisilicon/hispark_pegasus/sdk_liteos/build/scripts/scons_env_cfg.py"
txt = p.read_text(encoding="utf-8")
old = (
    "        env_path_param = os.environ['PATH'].split(';')\n"
    "        for param in env_path_param:\n"
    "            compiler = os.path.join(param, 'riscv32-unknown-elf-gcc.exe')"
)
new = (
    "        exe = 'riscv32-unknown-elf-gcc.exe' if os.name == 'nt' else 'riscv32-unknown-elf-gcc'\n"
    "        env_path_param = os.environ.get('PATH', '').split(os.pathsep)\n"
    "        for param in env_path_param:\n"
    "            compiler = os.path.join(param, exe)"
)
if old in txt:
    p.write_text(txt.replace(old, new), encoding="utf-8")

# 3. 修复 build_nv.py 中硬编码的 cdbm.exe
p = sdk / "src/device/hisilicon/hispark_pegasus/sdk_liteos/tools/nvtool/build_nv.py"
txt = p.read_text(encoding="utf-8")
if "'cdbm.exe'" in txt:
    p.write_text(
        txt.replace("'cdbm.exe'", "('cdbm.exe' if os.name == 'nt' else 'cdbm')"),
        encoding="utf-8",
    )

# 4. 去除 boot 构建脚本中 Windows 定制版 hcc 专属参数 -Wa,-enable-c-lbu-sb
for rel in (
    "src/device/hisilicon/hispark_pegasus/sdk_liteos/boot/loaderboot/SConscript",
    "src/device/hisilicon/hispark_pegasus/sdk_liteos/boot/flashboot/SConscript",
):
    p = sdk / rel
    txt = p.read_text(encoding="utf-8")
    if '"-Wa,-enable-c-lbu-sb", ' in txt:
        p.write_text(txt.replace('"-Wa,-enable-c-lbu-sb", ', ""), encoding="utf-8")

# 5. 将 wifi-iot/app/BUILD.gn 切换到本项目固件目标
gn = sdk / "src/applications/sample/wifi-iot/app/BUILD.gn"
txt = gn.read_text(encoding="utf-8")
if "//project/firmware:project" not in txt:
    txt = txt.replace(
        '"//vendor/pzkj/pz_hi3861/demo:demo",',
        '# "//vendor/pzkj/pz_hi3861/demo:demo",\n        "//project/firmware:project",',
    )
    gn.write_text(txt, encoding="utf-8")
PY
}

#######################################
# 生成适配当前编译模式（docker 或 native）的 ohos_config.json。
# Globals:
#   SDK_DIR
#   MODE
# Arguments:
#   None
#######################################
write_ohos_config() {
  local root_path="/sdk/src"
  if [[ "${MODE}" == "native" ]]; then
    root_path="${SDK_DIR}/src"
  fi

  cat <<EOF > "${SDK_DIR}/src/ohos_config.json"
{
  "root_path": "${root_path}",
  "board": "hispark_pegasus",
  "kernel": "liteos_m",
  "product": "wifiiot_hispark_pegasus",
  "product_path": "${root_path}/vendor/hisilicon/hispark_pegasus",
  "device_path": "${root_path}/device/hisilicon/hispark_pegasus/sdk_liteos"
}
EOF
}

#######################################
# 脚本主入口：解析参数并依次执行解压、权限修复、补丁与链接。
# Globals:
#   SDK_DIR, ZIP_PATH, MODE, REPO_ROOT
# Arguments:
#   命令行选项参数。
#######################################
main() {
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --sdk) SDK_DIR="$2"; shift 2 ;;
      --zip) ZIP_PATH="$2"; shift 2 ;;
      --mode) MODE="$2"; shift 2 ;;
      -h|--help) usage; exit 0 ;;
      *) echo "未知参数: $1" >&2; usage; exit 1 ;;
    esac
  done

  if [[ -n "${ZIP_PATH}" ]]; then
    local parent_dir
    parent_dir="$(dirname "${SDK_DIR}")"
    mkdir -p "${parent_dir}"
    echo "[setup] 按 GBK 编码解压 SDK: ${ZIP_PATH} -> ${parent_dir}"
    unzip -q -O GBK "${ZIP_PATH}" -d "${parent_dir}"
  fi

  if [[ ! -d "${SDK_DIR}/src" ]]; then
    echo "错误: 未找到 ${SDK_DIR}/src，请检查 --sdk 或指定 --zip。" >&2
    exit 1
  fi

  # 厂商原始 zip 可能携带 Windows 预编译的 src/out（build.ninja 写死 gn.exe），
  # 保留它会导致 Linux 首次增量编译失败，检测到即自动清理。
  local ninja_file="${SDK_DIR}/src/out/hispark_pegasus/wifiiot_hispark_pegasus/build.ninja"
  if [[ -f "${ninja_file}" ]] && grep -qiE 'gn\.exe|win64-x64' "${ninja_file}"; then
    echo "[setup] 检测到残留的 Windows 编译缓存（src/out），正在清理..."
    rm -rf "${SDK_DIR}/src/out"
  fi

  echo "[setup] 补齐 Linux 构建工具与 ELF 可执行权限，并转换脚本换行符..."
  chmod +x "${SDK_DIR}/src/prebuilts/build-tools/linux-x86/bin/gn" \
           "${SDK_DIR}/src/prebuilts/build-tools/linux-x86/bin/ninja"
  find "${SDK_DIR}/src" -path "${SDK_DIR}/src/out" -prune -o -type f -name '*.sh' -exec chmod +x {} + -exec sed -i 's/\r$//' {} +
  # 仅对 sdk_liteos/tools 下的 Linux ELF 二进制补齐可执行权限
  find "${SDK_DIR}/src/device/hisilicon/hispark_pegasus/sdk_liteos/tools" -type f -exec file {} + \
    | grep ELF | cut -d: -f1 | xargs -r chmod +x

  echo "[setup] 应用 4 处 Linux 适配补丁并接入 //project/firmware:project..."
  patch_sdk_for_linux

  echo "[setup] 软链挂载仓库: ${SDK_DIR}/src/project -> ${REPO_ROOT}"
  ln -sfn "${REPO_ROOT}" "${SDK_DIR}/src/project"

  write_ohos_config
  echo "[setup] 完成！下一步可运行: scripts/build_hi3861.sh --${MODE} --sdk ${SDK_DIR}"
}

main "$@"
