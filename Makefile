# EXTREME Optimization Makefile for HX370
TARGET = hx370-metrics
SRC = hx370-metrics-extreme.c

# Compiler
CC = clang
CFLAGS = -std=gnu11 -Wall -Wextra -Werror

# Suppress specific warnings that are false positives
CFLAGS += -Wno-unknown-attributes

# Active core detection method (0=freq>0, 1=threshold, 2=C-state)
# 1 = RECOMMENDED (balanced speed/accuracy)
ACTIVE_METHOD ?= 1
CFLAGS += -DACTIVE_DETECTION_METHOD=$(ACTIVE_METHOD)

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

.PHONY: all clean pgo pgo-clean test benchmark install extreme

# Default: PGO build
all: pgo

# Standard optimized build (no PGO)
standard: $(SRC)
	$(CC) $(CFLAGS) $(OPT_FLAGS) $(SRC) -o $(TARGET) $(LDFLAGS)
	@strip --strip-all --remove-section=.comment --remove-section=.note $(TARGET) 2>/dev/null || strip -s $(TARGET)
	@echo "Built: $(TARGET) (standard)"
	@ls -lh $(TARGET)

# PGO optimized build (RECOMMENDED)
pgo: pgo-clean
	@echo "==> Stage 1: Instrumentation build..."
	@mkdir -p $(PROFDIR)
	$(CC) $(CFLAGS) $(OPT_FLAGS) -fprofile-generate=$(PROFDIR) $(SRC) -o $(TARGET)-profgen $(LDFLAGS)
	
	@echo "==> Stage 2: Training (200 iterations)..."
	@for i in $$(seq 1 200); do \
		./$(TARGET)-profgen > /dev/null 2>&1; \
		if [ $$((i % 10)) -eq 0 ]; then sleep 0.001; fi; \
	done
	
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

# Clean PGO data
pgo-clean:
	@rm -rf $(PROFDIR)
	@rm -f $(TARGET)-profgen

# Clean all
clean: pgo-clean
	@rm -f $(TARGET)
	@rm -f /tmp/.hx370_metrics_cache
	@echo "Cleaned."

# Test run
test: $(TARGET)
	@echo "Testing on Zen 5c core (CPU $(AFFINITY_CORE))..."
	@echo ""
	@./$(TARGET)
	@echo ""
	@echo "Cache: /tmp/.hx370_metrics_cache"
	@ls -lh /tmp/.hx370_metrics_cache 2>/dev/null || echo "  (will be created on first run)"
	@echo ""
	@echo "Process will run with:"
	@echo "  - SCHED_IDLE priority (lowest)"
	@echo "  - Nice value: 19"
	@echo "  - CPU affinity: Core $(AFFINITY_CORE) (Zen 5c)"

# Benchmark
benchmark: $(TARGET)
	@which hyperfine > /dev/null || (echo "Install: cargo install hyperfine" && exit 1)
	@echo "Benchmarking on Zen 5c core..."
	@hyperfine --warmup 20 --runs 200 --style full './$(TARGET)'

# Detailed benchmark with statistics
benchmark-detailed: $(TARGET)
	@which hyperfine > /dev/null || (echo "Install: cargo install hyperfine" && exit 1)
	@echo "Detailed benchmark (500 runs)..."
	@hyperfine --warmup 50 --runs 500 --export-markdown benchmark.md './$(TARGET)'
	@echo ""
	@cat benchmark.md

# Compare standard vs PGO
compare: clean
	@which hyperfine > /dev/null || (echo "Install: cargo install hyperfine" && exit 1)
	@echo "Building standard version..."
	@$(MAKE) standard > /dev/null
	@mv $(TARGET) $(TARGET)-standard
	@echo "Building PGO version..."
	@$(MAKE) pgo > /dev/null
	@mv $(TARGET) $(TARGET)-pgo
	@echo ""
	@echo "==> Benchmarking standard vs PGO..."
	@hyperfine --warmup 20 --runs 100 \
		--style full \
		--export-markdown comparison.md \
		'./$(TARGET)-standard' \
		'./$(TARGET)-pgo'
	@echo ""
	@cat comparison.md
	@rm -f $(TARGET)-standard
	@mv $(TARGET)-pgo $(TARGET)

# Verify CPU affinity
verify-affinity: $(TARGET)
	@echo "Verifying CPU affinity..."
	@bash -c 'PID=$$(./$(TARGET) & echo $$!); sleep 0.1; taskset -cp $$PID; kill $$PID 2>/dev/null'

# Profile with perf
profile: $(TARGET)
	@which perf > /dev/null || (echo "Install: perf (linux-tools)" && exit 1)
	@echo "Profiling with perf stat (100 iterations)..."
	@perf stat -r 100 -d ./$(TARGET)

# Memory profiling
memcheck: $(TARGET)
	@which valgrind > /dev/null || (echo "Install: valgrind" && exit 1)
	@echo "Memory check with valgrind..."
	@valgrind --tool=memcheck --leak-check=full ./$(TARGET)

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

# Help
help:
	@echo "HX370 EXTREME Metrics Makefile"
	@echo ""
	@echo "Targets:"
	@echo "  make              - Build with PGO (default, RECOMMENDED)"
	@echo "  make extreme      - Apply extreme post-processing"
	@echo "  make standard     - Build without PGO"
	@echo "  make test         - Test the binary"
	@echo "  make benchmark    - Benchmark with hyperfine"
	@echo "  make compare      - Compare standard vs PGO"
	@echo "  make profile      - Profile with perf"
	@echo "  make verify-affinity - Check CPU pinning"
	@echo "  make install      - Install to system"
	@echo "  make clean        - Clean everything"
	@echo ""
	@echo "Active Core Detection Methods:"
	@echo "  ACTIVE_METHOD=0   - Any freq > 0 (fast, scheduler view)"
	@echo "  ACTIVE_METHOD=1   - Freq > 1.4GHz threshold (DEFAULT, balanced)"
	@echo "  ACTIVE_METHOD=2   - C-state check (most accurate, slower)"
	@echo ""
	@echo "Usage: make ACTIVE_METHOD=2"
	@echo ""
	@echo "Optimizations:"
	@echo "  - march=native (detects exact CPU features)"
	@echo "  - SCHED_IDLE priority (zero CPU budget)"
	@echo "  - Pinned to CPU 4 (Zen 5c compact core)"
	@echo "  - Profile-Guided Optimization"
	@echo "  - Ultra-aggressive stripping"
	@echo "  - Zero-copy, zero-alloc design"
	@echo ""
	@echo "Expected performance on HX370:"
	@echo "  Cold cache: ~1-2ms (first run)"
	@echo "  Hot cache:  ~100-200μs (typical)"
	@echo "  Best case:  ~50-80μs"

.DEFAULT_GOAL := all
