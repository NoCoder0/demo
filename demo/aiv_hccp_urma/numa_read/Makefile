# Run from aiv_hccp_urma with make -f numa_read/Makefile.
.DEFAULT_GOAL := numa
include Makefile
NUMA_DIR := numa_read
NUMA_HOST := $(NUMA_DIR)/bench
NUMA_KERNEL := $(NUMA_DIR)/udma.o

.PHONY: numa
numa: $(NUMA_HOST) $(NUMA_KERNEL) $(NUMA_DIR)/smoke/bench $(NUMA_DIR)/smoke/udma.o

$(NUMA_DIR)/smoke/bench: $(NUMA_DIR)/bench.cpp $(NUMA_DIR)/host_target.h $(wildcard host/*.h common/*.h) Makefile $(NUMA_DIR)/Makefile
	@mkdir -p $(@D)
	$(CXX) $(HOST_FLAGS) -I/usr/include/ub/umdk/urma $< $(HOST_LIBS) -lurma -o $@

$(NUMA_DIR)/smoke/udma.o: kernel/udma.cpp common/udma.h Makefile $(NUMA_DIR)/Makefile
	@mkdir -p $(@D)
	$(CCEC) -c $(KERNEL_FLAGS) -I. $< -o $@.tmp.o
	$(LLD) -m aicorelinux -Ttext=0 $@.tmp.o -static -o $@

$(NUMA_HOST): $(NUMA_DIR)/bench.cpp $(NUMA_DIR)/host_target.h $(wildcard host/*.h common/*.h) ../read_bench/read_bench.h Makefile $(NUMA_DIR)/Makefile
	$(CXX) $(HOST_FLAGS) -I/usr/include/ub/umdk/urma -DAIV_BENCH_DEFER -DAIV_READ_BENCH $< $(HOST_LIBS) -lurma -o $@

$(NUMA_KERNEL): kernel/udma.cpp common/udma.h Makefile $(NUMA_DIR)/Makefile
	$(CCEC) -c $(KERNEL_FLAGS) -DAIV_BENCH_DEFER -DAIV_BENCH_UB -I. $< -o $@.tmp.o
	$(LLD) -m aicorelinux -Ttext=0 $@.tmp.o -static -o $@
