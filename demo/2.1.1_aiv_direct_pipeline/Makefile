# Ascend 950 / CANN 9.2.1. 先 source /usr/local/Ascend/cann/set_env.sh
ASCEND_HOME_PATH ?= /usr/local/Ascend/cann
ASC := $(ASCEND_HOME_PATH)/asc
CCEC ?= $(ASCEND_HOME_PATH)/bin/ccec
LLD ?= $(ASCEND_HOME_PATH)/bin/ld.lld
AICORE_ARCH ?= dav-c310-vec

HOST_FLAGS := -std=c++17 -O2 -Wall -Wextra -pthread \
              -I$(ASCEND_HOME_PATH)/include -I$(ASCEND_HOME_PATH)/include/hccl
HOST_LIBS := -L$(ASCEND_HOME_PATH)/lib64 -lhcomm -lhccl -lascendcl -lc_sec
KERNEL_FLAGS := -x cce -std=c++17 -O2 --cce-aicore-arch=$(AICORE_ARCH) --cce-aicore-only \
                -mllvm -cce-aicore-function-stack-size=0x8000 \
                -mllvm -cce-aicore-stack-size=0x8000 -mllvm -cce-aicore-addr-transform \
                -I$(ASC) -I$(ASC)/include -I$(ASC)/impl -I$(ASCEND_HOME_PATH)/include \
                -I$(ASC)/include/basic_api -I$(ASC)/include/adv_api -I$(ASC)/include/interface \
                -I$(ASC)/impl/basic_api -I$(ASC)/include/utils

KERNEL_OBJ := dynamicio_aiv_direct.o
HOST_BIN := dynamicio_demo
DEVICES ?= 0 1
CORES ?= 2
BLOCKS ?= 8192

.PHONY: all run link-only clean help
all: $(KERNEL_OBJ) $(HOST_BIN)

$(KERNEL_OBJ): kernel/aiv_direct_pipeline.cpp kernel/aiv_direct_pipeline.h Makefile
	$(CCEC) -c $(KERNEL_FLAGS) $< -o $@.tmp.o
	$(LLD) -m aicorelinux -Ttext=0 $@.tmp.o -static -o $@

$(HOST_BIN): host/main.cpp Makefile
	$(CXX) $(HOST_FLAGS) $< $(HOST_LIBS) -o $@

link-only: $(HOST_BIN)
	./$(HOST_BIN) --link-only $(DEVICES) $(CORES) $(BLOCKS)

run: all
	./$(HOST_BIN) ./$(KERNEL_OBJ) $(DEVICES) $(CORES) $(BLOCKS)

clean:
	rm -f $(HOST_BIN) $(KERNEL_OBJ) $(KERNEL_OBJ).tmp.o

help:
	@echo 'make                        构建 Host 和 AIV kernel'
	@echo 'make link-only DEVICES="0 1"   仅验证双端通道和内存交换'
	@echo 'make run DEVICES="0 1" CORES=2 BLOCKS=8192'
	@echo 'make clean                  清理构建产物'
