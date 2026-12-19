#!/usr/bin/env bash
#
# Hi3861 固件 Linux/WSL 编译入口，支持 Docker 容器编译（默认）与本机纯命令行编译两种模式。

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
SDK_DIR="${HOME}/hi3861_hdu_iot_application"
IMAGE_NAME="hi3861-ohos-builder:v1"
MODE="docker"
FULL_BUILD=""

#######################################
# 打印命令行用法说明。
# Globals:
#   SDK_DIR, IMAGE_NAME
# Arguments:
#   None
#######################################
usage() {
  cat <<EOF
用法: $(basename "$0") [选项]

选项:
  --docker          使用 Docker 镜像编译（默认，镜像名: ${IMAGE_NAME}）
  --native          使用本机已安装的 hb + gcc_riscv32 纯命令行编译
  --sdk <目录>      Hi3861 SDK 目录（默认: ${SDK_DIR}）
  --clean           执行全量重编（hb build -f）
  -h, --help        显示本帮助
EOF
}

#######################################
# 在 Docker 容器内执行 Hi3861 固件编译。
# Globals:
#   SDK_DIR, REPO_ROOT, IMAGE_NAME, FULL_BUILD
# Arguments:
#   None
#######################################
build_with_docker() {
  if ! docker image inspect "${IMAGE_NAME}" >/dev/null 2>&1; then
    echo "[build] 未检测到镜像 ${IMAGE_NAME}，开始构建..."
    docker build -t "${IMAGE_NAME}" "${REPO_ROOT}/docker/hi3861"
  fi

  # 确保 ohos_config.json 指向容器内 /sdk/src
  "${SCRIPT_DIR}/setup_sdk_linux.sh" --sdk "${SDK_DIR}" --mode docker >/dev/null

  docker run --rm     -v "${SDK_DIR}:/sdk"     -v "${REPO_ROOT}:/sdk/src/project"     "${IMAGE_NAME}"     bash -c "pip3 install --no-deps --no-build-isolation /sdk/src/build/lite >/dev/null && hb build ${FULL_BUILD}"
}

#######################################
# 使用本机命令行环境（hb + gcc_riscv32）直接编译 Hi3861 固件。
# Globals:
#   SDK_DIR, FULL_BUILD
# Arguments:
#   None
#######################################
build_native() {
  for cmd in hb riscv32-unknown-elf-gcc scons; do
    if ! command -v "${cmd}" >/dev/null 2>&1; then
      echo "错误: 本机未找到 ${cmd}，请检查 PATH 或改用 --docker 模式。" >&2
      exit 1
    fi
  done

  "${SCRIPT_DIR}/setup_sdk_linux.sh" --sdk "${SDK_DIR}" --mode native >/dev/null
  export PATH="${SDK_DIR}/src/prebuilts/build-tools/linux-x86/bin:${PATH}"
  (cd "${SDK_DIR}/src" && hb build ${FULL_BUILD})
}

#######################################
# 脚本主入口：解析参数、触发编译并校验产物。
# Globals:
#   MODE, SDK_DIR, FULL_BUILD
# Arguments:
#   命令行选项参数。
#######################################
main() {
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --docker) MODE="docker"; shift ;;
      --native) MODE="native"; shift ;;
      --sdk) SDK_DIR="$2"; shift 2 ;;
      --clean) FULL_BUILD="-f"; shift ;;
      -h|--help) usage; exit 0 ;;
      *) echo "未知参数: $1" >&2; usage; exit 1 ;;
    esac
  done

  if [[ "${MODE}" == "docker" ]]; then
    build_with_docker
  else
    build_native
  fi

  local out_bin="${SDK_DIR}/src/out/hispark_pegasus/wifiiot_hispark_pegasus/Hi3861_wifiiot_app_allinone.bin"
  if [[ -f "${out_bin}" ]]; then
    echo "[build] 成功: ${out_bin} ($(stat -c%s "${out_bin}") bytes)"
  else
    echo "错误: 未生成预期固件 ${out_bin}" >&2
    exit 1
  fi
}

main "$@"
