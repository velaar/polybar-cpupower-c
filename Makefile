# EXTREME Optimization Makefile for HX370 - 30K+ iteration version
TARGET = hx370-metrics
SRC = main.c

# Compiler
CC = clang
CFLAGS = -std=gnu11 -Wall -Wextra -Werror

# Suppress specific warnings that are false positives
CFLAGS += -Wno-unknown-attributes

# EXTREME optimization flags
OPT_FLAGS = -O3 -march=native -mtune=native -flto=thin
OPT_FLAGS += -fomit-frame-pointer -ffast-math -funroll-loops
OPT_FLAGS += -fno-plt -fno-stack-protector -fno-unwind-tables
OPT_FLAGS += -fno-asynchronous-unwind-tables -fno-math-errno
OPT_FLAGS += -ffunction-sections -fdata-sections
OPT_FLAGS += -fmerge-all-constants -fno-semantic-interposition
OPT_FLAGS += -fstrict-aliasing -fstrict-overflow

# Additional micro-optimizations
OPT_FLAGS += -momit-leaf-frame-pointer -mprefer-vector-width=256
OPT_FLAGS += -fno-exceptions -fno-rtti

# Linker flags - aggressive stripping
LDFLAGS = -Wl,--gc-sections -Wl,-O3 -Wl,--as-needed
LDFLAGS += -Wl,--strip-all -Wl,--build-id=none -Wl,--hash-style=gnu
LDFLAGS += -flto=thin -fuse-ld=lld

# PGO directories
PROFDIR = ./pgo-data
PROFDATA = $(PROFDIR)/default.profdata

# PGO iteration counts
PGO_ITERATIONS = 30000
BENCHMARK_ITERATIONS = 30000

.PHONY: all clean pgo pgo-clean test benchmark install extreme debug

# Default: PGO build
all: pgo

# Standard optimized build (no PGO)
standard: $(SRC)
	$(CC) $(CFLAGS) $(OPT_FLAGS) $(SRC) -o $(TARGET) $(LDFLAGS)
	@strip --strip-all --remove-section=.comment --remove-section=.note $(TARGET) 2>/dev/null || strip -s $(TARGET)
	@echo "Built: $(TARGET) (standard)"
	@ls -lh $(TARGET)

# PGO optimized build (RECOMMENDED) - 30K iterations
pgo: pgo-clean
	@echo "==> Stage 1: Instrumentation build..."
	@mkdir -p $(PROFDIR)
	$(CC) $(CFLAGS) $(OPT_FLAGS) -fprofile-generate=$(PROFDIR) $(SRC) -o $(TARGET)-profgen $(LDFLAGS)
	
	@echo "==> Stage 2: Training ($(PGO_ITERATIONS) iterations)..."
	@echo "    This will take a few minutes..."
	@bash -c "for ((i = 1; i <= $(PGO_ITERATIONS); ++i)); do \
		./$(TARGET)-profgen > /dev/null 2>&1; \
		if (( i % 1000 == 0 || i == $(PGO_ITERATIONS) )); then \
			printf '    Progress: %d/%d\n' "$$i" $(PGO_ITERATIONS); \
		fi; \
	done"
	
	@echo "==> Stage 3: Merging profiles..."
	llvm-profdata merge -output=$(PROFDATA) $(PROFDIR)/*.profraw
	
	@echo "==> Stage 4: Optimized build with profile..."
	$(CC) $(CFLAGS) $(OPT_FLAGS) -fprofile-use=$(PROFDATA) $(SRC) -o $(TARGET) $(LDFLAGS)
	@strip --strip-all --remove-section=.comment --remove-section=.note $(TARGET) 2>/dev/null || strip -s $(TARGET)
	
	@rm -f $(TARGET)-profgen
	@echo ""
	@echo "✓ PGO build complete!"
	@ls -lh $(TARGET)
	@echo ""
	@size $(TARGET)

# Quick PGO with fewer iterations (for testing)
pgo-quick: pgo-clean
	@echo "==> Quick PGO build (400 iterations)..."
	@mkdir -p $(PROFDIR)
	$(CC) $(CFLAGS) $(OPT_FLAGS) -fprofile-generate=$(PROFDIR) $(SRC) -o $(TARGET)-profgen $(LDFLAGS)
	@bash -c "for i in {1..400}; do ./$(TARGET)-profgen > /dev/null 2>&1; if (( i % 10 == 0 )); then sleep 0.001; fi; done"
	llvm-profdata merge -output=$(PROFDATA) $(PROFDIR)/*.profraw
	$(CC) $(CFLAGS) $(OPT_FLAGS) -fprofile-use=$(PROFDATA) $(SRC) -o $(TARGET) $(LDFLAGS)
	@strip --strip-all --remove-section=.comment --remove-section=.note $(TARGET) 2>/dev/null || strip -s $(TARGET)
	@rm -f $(TARGET)-profgen
	@echo "✓ Quick PGO build complete!"

# EXTREME mode - all optimizations + manual tuning
extreme: pgo
	@echo ""
	@echo "==> Applying extreme post-processing..."
	@# Additional stripping
	@strip --strip-all --remove-section=.comment --remove-section=.note.gnu.build-id $(TARGET) 2>/dev/null || true
	@# Optimize for size after performance optimizations
	@objcopy --remove-section=.eh_frame --remove-section=.eh_frame_hdr $(TARGET) 2>/dev/null || true
	@echo "✓ Extreme optimizations applied!"
	@ls -lh $(TARGET)

# Debug build with all debug output
debug: clean
	@echo "Building debug version..."
	$(CC) -std=gnu11 -g -O0 -DDEBUG_MODE=1 $(SRC) -o $(TARGET)
	@echo "✓ Debug build complete!"
	@echo ""
	@echo "Run with: ./$(TARGET)"
	@echo "Or set HX370_DEBUG=1 for any build"

# Clean PGO data
pgo-clean:
	@rm -rf $(PROFDIR)
	@rm -f $(TARGET)-profgen

# Clean all
clean: pgo-clean
	@rm -f $(TARGET)
	@rm -f /tmp/.hx370_metrics_cache
	@echo "Cleaned."

# Test run with debug output
test: $(TARGET)
	@echo "Testing on Zen 5c core (CPU $(AFFINITY_CORE))..."
	@echo ""
	@echo "=== Running with debug output ==="
	@HX370_DEBUG=1 ./$(TARGET)
	@echo ""
	@echo "=== Running again (for power measurement) ==="
	@sleep 5
	@HX370_DEBUG=1 ./$(TARGET)
	@echo ""
	@echo "Cache: /tmp/.hx370_metrics_cache"
	@ls -lh /tmp/.hx370_metrics_cache 2>/dev/null || echo "  (will be created on first run)"

# Test without debug
test-quiet: $(TARGET)
	@echo "Testing (quiet mode)..."
	@./$(TARGET)
	@echo ""
	@sleep 5
	@./$(TARGET)

# Benchmark with hyperfine - 30K iterations
benchmark: $(TARGET)
	@which hyperfine > /dev/null || (echo "Install: cargo install hyperfine" && exit 1)
	@echo "Benchmarking with $(BENCHMARK_ITERATIONS) runs..."
	@echo "This will take several minutes..."
	@hyperfine --warmup 100 --runs $(BENCHMARK_ITERATIONS) \
		--style full \
		--export-markdown benchmark-30k.md \
		--export-json benchmark-30k.json \
		'./$(TARGET)'
	@echo ""
	@cat benchmark-30k.md
	@echo ""
	@echo "Results saved to:"
	@echo "  - benchmark-30k.md"
	@echo "  - benchmark-30k.json"

# Quick benchmark for testing (1000 runs)
benchmark-quick: $(TARGET)
	@which hyperfine > /dev/null || (echo "Install: cargo install hyperfine" && exit 1)
	@echo "Quick benchmark (1000 runs)..."
	@hyperfine --warmup 50 --runs 1000 --style full './$(TARGET)'

# Detailed benchmark with statistics
benchmark-detailed: $(TARGET)
	@which hyperfine > /dev/null || (echo "Install: cargo install hyperfine" && exit 1)
	@echo "Detailed benchmark with perf stats..."
	@hyperfine --warmup 50 --runs 5000 \
		--prepare 'sync; echo 3 | sudo tee /proc/sys/vm/drop_caches > /dev/null 2>&1 || true' \
		--export-markdown benchmark-detailed.md \
		'./$(TARGET)'
	@echo ""
	@cat benchmark-detailed.md

# Compare standard vs PGO with 30K runs
compare: clean
	@which hyperfine > /dev/null || (echo "Install: cargo install hyperfine" && exit 1)
	@echo "Building standard version..."
	@$(MAKE) standard > /dev/null
	@mv $(TARGET) $(TARGET)-standard
	@echo "Building PGO version (30K training iterations)..."
	@$(MAKE) pgo > /dev/null
	@mv $(TARGET) $(TARGET)-pgo
	@echo ""
	@echo "==> Benchmarking standard vs PGO (10K runs each)..."
	@hyperfine --warmup 100 --runs 10000 \
		--style full \
		--export-markdown comparison-30k.md \
		--export-json comparison-30k.json \
		'./$(TARGET)-standard' \
		'./$(TARGET)-pgo'
	@echo ""
	@cat comparison-30k.md
	@rm -f $(TARGET)-standard
	@mv $(TARGET)-pgo $(TARGET)
	@echo ""
	@echo "Results saved to:"
	@echo "  - comparison-30k.md"
	@echo "  - comparison-30k.json"

# Verify CPU affinity
verify-affinity: $(TARGET)
	@echo "Verifying CPU affinity..."
	@bash -c 'PID=$$(./$(TARGET) & echo $$!); sleep 0.1; taskset -cp $$PID; kill $$PID 2>/dev/null'

# Profile with perf
profile: $(TARGET)
	@which perf > /dev/null || (echo "Install: perf (linux-tools)" && exit 1)
	@echo "Profiling with perf stat (1000 iterations)..."
	@perf stat -r 1000 -d ./$(TARGET)

# Memory profiling
memcheck: $(TARGET)
	@which valgrind > /dev/null || (echo "Install: valgrind" && exit 1)
	@echo "Memory check with valgrind..."
	@valgrind --tool=memcheck --leak-check=full ./$(TARGET)

# Cache analysis
cache-perf: $(TARGET)
	@which perf > /dev/null || (echo "Install: perf (linux-tools)" && exit 1)
	@echo "Cache performance analysis..."
	@perf stat -r 1000 \
		-e cache-references,cache-misses,L1-dcache-loads,L1-dcache-load-misses \
		./$(TARGET)

# Install
install: $(TARGET)
	@install -Dm755 $(TARGET) /usr/local/bin/$(TARGET)
	@echo "Installed to /usr/local/bin/$(TARGET)"

# Show binary info
info: $(TARGET)
	@echo "Binary information:"
	@echo ""
	@file $(TARGET)
	@echo ""
	@size $(TARGET)
	@echo ""
	@readelf -h $(TARGET) | grep Machine
	@echo ""
	@objdump -f $(TARGET) | grep architecture

# Run system check
syscheck:
	@echo "System Check for HX370 Metrics"
	@echo "==============================="
	@echo ""
	@echo "CPU Info:"
	@grep "vendor_id\|model name\|cpu cores" /proc/cpuinfo | head -3
	@echo ""
	@echo "Available sensors:"
	@echo ""
	@echo "Temperature sensors:"
	@ls -1 /sys/class/hwmon/*/name 2>/dev/null | while read f; do echo "  $$(cat $$f): $$(dirname $$f)"; done || echo "  None found"
	@echo ""
	@echo "Power sensors:"
	@ls -1 /sys/class/powercap/*/energy_uj 2>/dev/null | head -3 || echo "  None found (may need root)"
	@echo ""
	@echo "CPU frequency paths:"
	@ls -1d /sys/devices/system/cpu/cpu*/cpufreq/scaling_cur_freq 2>/dev/null | wc -l | xargs echo "  Found" ; echo " cores"
	@echo ""
	@echo "Permissions:"
	@if [ -r /sys/class/powercap/intel-rapl:0/energy_uj ] || [ -r /sys/class/powercap/intel-rapl/*/energy_uj ]; then \
		echo "  ✓ Power monitoring: OK"; \
	else \
		echo "  ✗ Power monitoring: Need root (run with sudo for power metrics)"; \
	fi

# Help
help:
	@echo "HX370 EXTREME Metrics Makefile - 30K Iteration Edition"
	@echo ""
	@echo "Build Targets:"
	@echo "  make              - Build with PGO (30K iterations, RECOMMENDED)"
	@echo "  make pgo-quick    - Quick PGO build (400 iterations)"
	@echo "  make standard     - Build without PGO"
	@echo "  make extreme      - Apply extreme post-processing"
	@echo "  make debug        - Build with debug symbols and output"
	@echo ""
	@echo "Testing:"
	@echo "  make test         - Test with debug output"
	@echo "  make test-quiet   - Test without debug"
	@echo "  make syscheck     - Check system compatibility"
	@echo ""
	@echo "Benchmarking:"
	@echo "  make benchmark         - 30K iterations (production)"
	@echo "  make benchmark-quick   - 1K iterations (fast)"
	@echo "  make benchmark-detailed- 5K iterations with cache drops"
	@echo "  make compare           - Compare standard vs PGO (10K each)"
	@echo ""
	@echo "Analysis:"
	@echo "  make profile      - Profile with perf (1K runs)"
	@echo "  make cache-perf   - Cache performance analysis"
	@echo "  make memcheck     - Memory leak check"
	@echo "  make verify-affinity - Check CPU pinning"
	@echo ""
	@echo "Maintenance:"
	@echo "  make install      - Install to /usr/local/bin"
	@echo "  make info         - Show binary information"
	@echo "  make clean        - Clean everything"
	@echo ""
	@echo "Debug Mode:"
	@echo "  HX370_DEBUG=1 ./hx370-metrics"
	@echo ""
	@echo "Optimizations:"
	@echo "  - march=native (detects exact CPU features)"
	@echo "  - SCHED_IDLE priority (zero CPU budget)"
	@echo "  - Pinned to CPU 4 (Zen 5c compact core)"
	@echo "  - Profile-Guided Optimization (30K iterations)"
	@echo "  - Ultra-aggressive stripping"
	@echo "  - Zero-copy, zero-alloc design"
	@echo ""
	@echo "Expected performance on HX370:"
	@echo "  Cold cache: ~1-2ms (first run)"
	@echo "  Hot cache:  ~100-200μs (typical)"
	@echo "  Best case:  ~50-80μs"
	@echo ""
	@echo "First Run:"
	@echo "  1. make           # Build (takes ~5 min for 30K PGO iterations)"
	@echo "  2. make syscheck  # Verify your system"
	@echo "  3. make test      # Test with debug output"
	@echo "  4. make benchmark # Full 30K benchmark"

.DEFAULT_GOAL := all
