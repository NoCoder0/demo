# ---------------------------------------------------------------------------
# DynamicIO 2.1.1 三阶段流水 Demo 构建脚本
#
# 产物：
#   dynamicio_aiv_direct.o  —— AIV kernel 二进制（由 ascendc 编译，供 runtime 加载）
#   dynamicio_demo          —— host 驱动可执行文件
#
# 用法（在已 source CANN set_env.sh 的 shell 中）：
#   make            # 全部构建
#   make run        # 构建并运行
#   make clean
# ---------------------------------------------------------------------------

ifndef ASCEND_HOME_PATH
    $(error "ASCEND_HOME_PATH 未设置。请先执行: source /path/to/Ascend/cann/set_env.sh")
endif

ASCEND_INC := $(ASCEND_HOME_PATH)/include
ASCEND_LIB := $(ASCEND_HOME_PATH)/lib64
ASCENDC    := $(ASCEND_HOME_PATH)/compiler/bin/ascendc
CANNPACK   := $(ASCEND_HOME_PATH)/compiler/tikcpp

# 补充：hcomm 仓库内的头文件（HcommChannelGetStatus / hcomm_res_defs.h 等）
# 如果你的环境里 CANN 安装包已包含这些公开头，可以留空。
HCOMM_REPO ?= ../../hcomm
HCOMM_INC  := -I$(HCOMM_REPO)/include -I$(HCOMM_REPO)/include/hccl

HOST_CXXFLAGS := -std=c++17 -O2 -g -Wall -Wextra -Wno-unused-parameter -pthread
HOST_INCS     := -I$(ASCEND_INC) $(HCOMM_INC)
HOST_LIBS     := -L$(ASCEND_LIB) -lhccl -lascendcl -lpthread

KERNEL_SRC := kernel/aiv_direct_pipeline.cpp
KERNEL_OBJ := dynamicio_aiv_direct.o
HOST_SRC   := host/main.cpp
HOST_BIN   := dynamicio_demo

# ascendc 编译 AIV kernel 的关键参数：
#   -x ascendc             按 Ascend C 方言编译
#   --cce-aicore-arch      指定目标架构（按你实际的芯片改，见下方说明）
#   -I .../tikcpp/...      设备侧内置头
AICORE_ARCH ?= dav-c220-vec

KERNEL_FLAGS := -x ascendc \
                --cce-aicore-arch=$(AICORE_ARCH) \
                -O3 \
                -I$(CANN_PACK)

.PHONY: all run clean help

all: $(KERNEL_OBJ) $(HOST_BIN)

$(KERNEL_OBJ): $(KERNEL_SRC) kernel/aiv_direct_pipeline.h
	$(ASCENDC) $(KERNEL_FLAGS) -c $(KERNEL_SRC) -o $(KERNEL_OBJ)
	@echo "[OK] kernel -> $(KERNEL_OBJ)"

$(HOST_BIN): $(HOST_SRC)
	g++ $(HOST_CXXFLAGS) $(HOST_INCS) $(HOST_SRC) $(HOST_LIBS) -o $(HOST_BIN)
	@echo "[OK] host   -> $(HOST_BIN)"

run: all
	./$(HOST_BIN) ./$(KERNEL_OBJ)

clean:
	rm -f $(KERNEL_OBJ) $(HOST_BIN)

help:
	@echo "make           构建 kernel .o 与 host 可执行文件"
	@echo "make run       构建并运行"
	@echo "make clean     清理产物"
	@echo ""
	@echo "可覆盖变量："
	@echo "  AICORE_ARCH=dav-c220-vec   AIV 目标架构（Ascend 950 系列）"
	@echo "  HCOMM_REPO=../../hcomm     hcomm 仓库路径（获取公开头文件）"
