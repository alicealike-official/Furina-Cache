CXX = g++
CXXFLAGS = -std=c++17 -Wall -Wextra -g

INCLUDES = -IDCache -IICache -ICommon -IMEM -Itest
LIBS =

BUILD_DIR = build
HEADERS = $(wildcard DCache/*.hpp) $(wildcard ICache/*.hpp) $(wildcard Common/*.hpp) $(wildcard MEM/*.hpp)
PARAM_CFG = ../Config/param.cfg
PARAM_SCRIPT = ../scripts/gen_params.py
PARAM_STAMP = $(BUILD_DIR)/.param_stamp

# ---- DCacheMem 基础测试 ----
DCACHE_MEM_TARGET = $(BUILD_DIR)/test_dcache_mem
all: dcache-mem icache-mem
dcache-mem: $(DCACHE_MEM_TARGET)
$(DCACHE_MEM_TARGET): $(BUILD_DIR)/test/test_dcache_mem.o
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LIBS)
run: run-dcache-mem
run-dcache-mem: dcache-mem
	./$(DCACHE_MEM_TARGET)

# param.cfg 是唯一参数源；cfg 或生成脚本变化时先重新生成 C++/Scala 参数文件。
$(PARAM_STAMP): $(PARAM_CFG) $(PARAM_SCRIPT)
	@mkdir -p $(BUILD_DIR)
	python3 $(PARAM_SCRIPT)
	@touch $@

.PHONY: gen-params check-params
gen-params:
	python3 $(PARAM_SCRIPT)
check-params:
	python3 $(PARAM_SCRIPT) --check

$(BUILD_DIR)/test/%.o: test/%.cpp $(HEADERS) $(PARAM_STAMP)
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -c $< -o $@

# ---- WriteBackBuffer 单元测试（黑盒，不依赖 SystemC）----
WBB_TARGET = $(BUILD_DIR)/test_dcache_wbb
dcache-wbb: $(WBB_TARGET)
$(WBB_TARGET): $(BUILD_DIR)/test/test_wbb.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-dcache-wbb: dcache-wbb
	./$(WBB_TARGET)

# ---- WriteBackBufferShared 单元测试（数据槽 / Track 解耦）----
WBB_SHARED_TARGET = $(BUILD_DIR)/test_dcache_wbb_shared
dcache-wbb-shared: $(WBB_SHARED_TARGET)
$(WBB_SHARED_TARGET): $(BUILD_DIR)/test/test_wbb_shared.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-dcache-wbb-shared: dcache-wbb-shared
	./$(WBB_SHARED_TARGET)

# ---- DCache MSHR 单元测试（黑盒，不依赖 SystemC）----
DCACHE_MSHR_TARGET = $(BUILD_DIR)/test_dcache_mshr
dcache-mshr: $(DCACHE_MSHR_TARGET)
$(DCACHE_MSHR_TARGET): $(BUILD_DIR)/test/test_dcache_mshr.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-dcache-mshr: dcache-mshr
	./$(DCACHE_MSHR_TARGET)

# ---- DCache MSHRShared 单元测试（共享 Slot / 动态 Entry）----
DCACHE_MSHR_SHARED_TARGET = $(BUILD_DIR)/test_dcache_mshr_shared
dcache-mshr-shared: $(DCACHE_MSHR_SHARED_TARGET)
$(DCACHE_MSHR_SHARED_TARGET): $(BUILD_DIR)/test/test_dcache_mshr_shared.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-dcache-mshr-shared: dcache-mshr-shared
	./$(DCACHE_MSHR_SHARED_TARGET)

# ---- DCache 共享 FillData 池与响应反压 ----
$(BUILD_DIR)/test/test_dcache_filldata.o: override CXXFLAGS += -UNDEBUG
$(BUILD_DIR)/test_dcache_filldata: $(BUILD_DIR)/test/test_dcache_filldata.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-dcache-filldata: $(BUILD_DIR)/test_dcache_filldata
	./$<

# ---- DCacheTop 集成测试（黑盒，不依赖 SystemC）----
DCACHE_TOP_TARGET = $(BUILD_DIR)/test_dcachetop
dcache-top: $(DCACHE_TOP_TARGET)
$(DCACHE_TOP_TARGET): $(BUILD_DIR)/test/test_dcachetop.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-dcache-top: dcache-top
	./$(DCACHE_TOP_TARGET)

# ---- DCacheTop 完整测试（内部数据 + 状态）----
DCACHE_TOP_FULL_TARGET = $(BUILD_DIR)/test_dcachetop_full
dcache-top-full: $(DCACHE_TOP_FULL_TARGET)
$(DCACHE_TOP_FULL_TARGET): $(BUILD_DIR)/test/test_dcachetop_full.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-dcache-top-full: dcache-top-full
	./$(DCACHE_TOP_FULL_TARGET)

# ---- DCache v2.1 仅按 Stage2 是否冻结接收请求 ----
$(BUILD_DIR)/test_dcache_stage2: $(BUILD_DIR)/test/test_dcache_stage2.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-dcache-stage2: $(BUILD_DIR)/test_dcache_stage2
	./$<

# ---- DCacheTop 性能统计测试（初步）----
DCACHE_PERF_TARGET = $(BUILD_DIR)/test_dcachetop_perf
dcache-perf: $(DCACHE_PERF_TARGET)
$(DCACHE_PERF_TARGET): $(BUILD_DIR)/test/test_dcachetop_perf.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-dcache-perf: dcache-perf
	./$(DCACHE_PERF_TARGET)

# ---- DCacheTop 性能矩阵（原模型 + 共享Slot / WBB 模型）----
DCACHE_PERF_MATRIX_TARGET = $(BUILD_DIR)/test_dcachetop_perf_matrix
dcache-perf-matrix: $(DCACHE_PERF_MATRIX_TARGET)
$(DCACHE_PERF_MATRIX_TARGET): $(BUILD_DIR)/test/test_dcachetop_perf_matrix.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-dcache-perf-matrix: dcache-perf-matrix
	./$(DCACHE_PERF_MATRIX_TARGET) full
run-dcache-perf-filldata: dcache-perf-matrix
	./$(DCACHE_PERF_MATRIX_TARGET) filldata
run-dcache-perf-policy: dcache-perf-matrix
	./$(DCACHE_PERF_MATRIX_TARGET) policy

# ---- DCache 子字访问测试（字节掩码 / 掩码历史 / 旁路 / 写回）----
DCACHE_SUBWORD_TARGET = $(BUILD_DIR)/test_dcache_subword
dcache-subword: $(DCACHE_SUBWORD_TARGET)
$(DCACHE_SUBWORD_TARGET): $(BUILD_DIR)/test/test_dcache_subword.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-dcache-subword: dcache-subword
	./$(DCACHE_SUBWORD_TARGET)

# ---- 替换策略单元测试（模板注入）----
POLICY_TARGET = $(BUILD_DIR)/test_policy
policy: $(POLICY_TARGET)
$(POLICY_TARGET): $(BUILD_DIR)/test/test_policy.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-policy: policy
	./$(POLICY_TARGET)

# ---- ICacheMem / ICacheMSHR / ICacheTop 测试 ----
ICACHE_MEM_TARGET = $(BUILD_DIR)/test_icache_mem
icache-mem: $(ICACHE_MEM_TARGET)
$(ICACHE_MEM_TARGET): $(BUILD_DIR)/test/test_icache_mem.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-icache-mem: icache-mem
	./$(ICACHE_MEM_TARGET)

ICACHE_MSHR_TARGET = $(BUILD_DIR)/test_icache_mshr
icache-mshr: $(ICACHE_MSHR_TARGET)
$(ICACHE_MSHR_TARGET): $(BUILD_DIR)/test/test_icache_mshr.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-icache-mshr: icache-mshr
	./$(ICACHE_MSHR_TARGET)

ICACHE_TOP_TARGET = $(BUILD_DIR)/test_icachetop
icache-top: $(ICACHE_TOP_TARGET)
$(ICACHE_TOP_TARGET): $(BUILD_DIR)/test/test_icachetop.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-icache-top: icache-top
	./$(ICACHE_TOP_TARGET)

# 共享池 ICacheMSHRShared / ICacheTopShared（方案 B）
ICACHE_MSHR_SHARED_TARGET = $(BUILD_DIR)/test_icache_mshr_shared
icache-mshr-shared: $(ICACHE_MSHR_SHARED_TARGET)
$(ICACHE_MSHR_SHARED_TARGET): $(BUILD_DIR)/test/test_icache_mshr_shared.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-icache-mshr-shared: icache-mshr-shared
	./$(ICACHE_MSHR_SHARED_TARGET)

ICACHE_TOP_SHARED_TARGET = $(BUILD_DIR)/test_icachetop_shared
icache-top-shared: $(ICACHE_TOP_SHARED_TARGET)
$(ICACHE_TOP_SHARED_TARGET): $(BUILD_DIR)/test/test_icachetop_shared.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-icache-top-shared: icache-top-shared
	./$(ICACHE_TOP_SHARED_TARGET)

# 固定槽和共享池共用同一套取指与内存握手检查。
ICACHE_TOP_TESTS = $(BUILD_DIR)/test/test_icachetop.o $(BUILD_DIR)/test/test_icachetop_shared.o \
                   $(BUILD_DIR)/test/test_icache_stage2.o
$(ICACHE_TOP_TESTS): test/ICacheTestbench.hpp
$(ICACHE_TOP_TESTS): override CXXFLAGS += -UNDEBUG
$(BUILD_DIR)/test_icache_stage2: $(BUILD_DIR)/test/test_icache_stage2.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-icache-stage2: $(BUILD_DIR)/test_icache_stage2
	./$<

ICACHE_PERF_TARGET = $(BUILD_DIR)/test_icache_perf
icache-perf: $(ICACHE_PERF_TARGET)
$(ICACHE_PERF_TARGET): $(BUILD_DIR)/test/test_icache_perf.o
	$(CXX) $(CXXFLAGS) -o $@ $^
run-icache-perf: icache-perf
	./$(ICACHE_PERF_TARGET)

# ---- 参数化配置契约测试（生成文件检查 + 默认配置运行时检查）----
CONFIG_TEST_SRC = test/test_config_contract.cpp
$(BUILD_DIR)/test_config_contract: $(CONFIG_TEST_SRC) $(HEADERS) $(PARAM_STAMP)
	@mkdir -p $(BUILD_DIR)
	python3 $(PARAM_SCRIPT) --check
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@
run-config-contract: $(BUILD_DIR)/test_config_contract
	./$(BUILD_DIR)/test_config_contract

# ---- SparseMemory 纯 C++ 测试----
$(BUILD_DIR)/test_sparse_memory: test/test_sparse_memory.cpp $(HEADERS)
	@mkdir -p $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(INCLUDES) $< -o $@
memory: $(BUILD_DIR)/test_sparse_memory
run-memory: memory
	./$(BUILD_DIR)/test_sparse_memory

.PHONY: all clean run dcache-mem run-dcache-mem \
	dcache-wbb run-dcache-wbb dcache-wbb-shared run-dcache-wbb-shared \
	dcache-mshr run-dcache-mshr dcache-mshr-shared run-dcache-mshr-shared run-dcache-filldata \
	dcache-top run-dcache-top dcache-top-full run-dcache-top-full run-dcache-stage2 \
	dcache-perf run-dcache-perf dcache-perf-matrix run-dcache-perf-matrix run-dcache-perf-policy run-dcache-perf-filldata \
	dcache-subword run-dcache-subword policy run-policy memory run-memory \
	icache-mem run-icache-mem icache-mshr run-icache-mshr icache-top run-icache-top \
	icache-mshr-shared run-icache-mshr-shared \
	icache-top-shared run-icache-top-shared run-icache-stage2 \
	icache-perf run-icache-perf run-config-contract

clean:
	rm -rf $(BUILD_DIR)/*

.PHONY: check
check:
	python3 -B ../scripts/run_checks.py
