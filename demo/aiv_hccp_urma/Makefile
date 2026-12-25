# Ascend 950 / CANN 9.2.1. 先 source /usr/local/Ascend/cann/set_env.sh
ASCEND_HOME_PATH ?= /usr/local/Ascend/cann
ASC := $(ASCEND_HOME_PATH)/asc
CCEC ?= $(ASCEND_HOME_PATH)/bin/ccec
LLD ?= $(ASCEND_HOME_PATH)/bin/ld.lld
AICORE_ARCH ?= dav-c310-vec

HCOMM_SRC ?= ../../../hcomm
HCCP_INC ?= $(if $(wildcard include/network/hccp_ctx.h),include/network,$(HCOMM_SRC)/src/base_comm/resources/hccp/inc/network)
VERBS_INC ?= $(if $(wildcard include/infiniband/verbs.h),include,$(HCOMM_SRC)/test/ut/platform/hccp/rdma_service_normal/include)
HOST_FLAGS := -std=c++17 -O2 -Wall -Wextra -pthread -I. -I$(HCCP_INC) \
              -I$(ASCEND_HOME_PATH)/include -I$(ASCEND_HOME_PATH)/pkg_inc -I$(ASCEND_HOME_PATH)/pkg_inc/runtime \
              -idirafter $(VERBS_INC)
HOST_LIBS := -L$(ASCEND_HOME_PATH)/lib64 -lra -lascendcl -lruntime
KERNEL_FLAGS := -x cce -std=c++17 -O2 --cce-aicore-arch=$(AICORE_ARCH) --cce-aicore-only \
                -mllvm -cce-aicore-function-stack-size=0x8000 \
                -mllvm -cce-aicore-stack-size=0x8000 -mllvm -cce-aicore-addr-transform \
                -I$(ASC) -I$(ASC)/include -I$(ASC)/impl -I$(ASCEND_HOME_PATH)/include \
                -I$(ASC)/include/basic_api -I$(ASC)/include/adv_api -I$(ASC)/include/interface \
                -I$(ASC)/impl/basic_api -I$(ASC)/include/utils

DEVICES ?= 0 1
EID_ARGS = $(if $(filter 2,$(words $(EIDS))),$(EIDS),$(error Pass both addresses with EIDS="EID0 EID1"))
.PHONY: all list link-only run check-eid check clean
all: udma_demo udma.o

udma_demo: host/main.cpp $(wildcard host/*.h) $(wildcard common/*.h) Makefile
	$(CXX) $(HOST_FLAGS) $< $(HOST_LIBS) -o $@

udma.o: kernel/udma.cpp common/udma.h Makefile
	$(CCEC) -c $(KERNEL_FLAGS) -I. $< -o $@.tmp.o
	$(LLD) -m aicorelinux -Ttext=0 $@.tmp.o -static -o $@

list: udma_demo
	./udma_demo list $(DEVICES)

link-only: udma_demo
	./udma_demo link $(DEVICES) $(EID_ARGS)

run: all
	./udma_demo read $(DEVICES) $(EID_ARGS) 2 8192 128

check-eid:
	@set -e; test_dir=$$(mktemp -d); trap 'rm -f "$$test_dir/check"; rmdir "$$test_dir"' EXIT; \
	$(CXX) $(HOST_FLAGS) tests/eid_args_test.cpp -o "$$test_dir/check"; \
	"$$test_dir/check"

check: all check-eid
	bash validate.sh $(DEVICES) $(EID_ARGS)

clean:
	rm -f udma_demo udma.o udma.o.tmp.o
