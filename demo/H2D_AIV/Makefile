# Standalone Linux build for CANN 9.2.1 / Ascend 950DT.
ASCEND_HOME_PATH ?= /usr/local/Ascend/cann
ASC := $(ASCEND_HOME_PATH)/asc
HCCP_INC ?= $(ASCEND_HOME_PATH)/include/network
URMA_INC ?= /usr/include/ub/umdk/urma
CCEC ?= $(ASCEND_HOME_PATH)/bin/ccec
AIV_LD ?= $(ASCEND_HOME_PATH)/bin/ld.lld

WARN := -std=c++17 -Wall -Wextra -pthread -I.
HOST_INC := -isystem $(HCCP_INC) -isystem $(URMA_INC) -isystem $(ASCEND_HOME_PATH)/include \
            -isystem $(ASCEND_HOME_PATH)/pkg_inc -isystem $(ASCEND_HOME_PATH)/pkg_inc/runtime
AIV_FLAGS := -x cce -std=c++17 -O2 --cce-aicore-only --cce-aicore-arch=dav-c310-vec \
             -mllvm -cce-aicore-function-stack-size=0x8000 -mllvm -cce-aicore-stack-size=0x8000 \
             -mllvm -cce-aicore-addr-transform -I. -I$(ASC) -I$(ASC)/include -I$(ASC)/impl \
             -I$(ASCEND_HOME_PATH)/include -I$(ASC)/include/basic_api -I$(ASC)/include/adv_api \
             -I$(ASC)/include/interface -I$(ASC)/impl/basic_api -I$(ASC)/include/utils

.PHONY: all host check-host test test-sanitize clean
all: host build/h2d_read.o
host: build/h2d_aiv

build:
	mkdir -p $@

build/h2d_aiv: host/main.cpp $(wildcard host/*.h) common/abi.h Makefile | build
	$(CXX) $(WARN) -O2 $(CPPFLAGS) $(HOST_INC) $(CXXFLAGS) $< -o $@ \
	    $(LDFLAGS) -L$(ASCEND_HOME_PATH)/lib64 -lra -lascendcl -lruntime -lurma

build/h2d_read.o: kernel/read.cpp kernel/submit.h common/abi.h Makefile | build
	$(CCEC) $(AIV_FLAGS) -c $< -o build/read.tmp.o
	$(AIV_LD) -m aicorelinux -Ttext=0 -static build/read.tmp.o -o $@

check-host: | build
	$(CXX) $(WARN) -O2 $(CPPFLAGS) $(HOST_INC) $(CXXFLAGS) -c host/main.cpp -o build/host-check.o

build/test_read: tests/test_read.cpp host/plan.h common/abi.h kernel/submit.h Makefile | build
	$(CXX) $(WARN) -O2 $(CXXFLAGS) $< -o $@

test: build/test_read
	./build/test_read

test-sanitize: | build
	$(CXX) $(WARN) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
	    tests/test_read.cpp -o build/test_sanitize
	./build/test_sanitize

clean:
	rm -f build/h2d_aiv build/read.tmp.o build/h2d_read.o build/host-check.o build/test_read build/test_sanitize
