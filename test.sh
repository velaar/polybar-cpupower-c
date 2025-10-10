#!/bin/bash
# Test script to compare active core detection methods

set -e

echo "================================================"
echo "Active Core Detection Method Comparison"
echo "================================================"
echo ""

# Colors
GREEN='\033[0;32m'
BLUE='\033[0;34m'
YELLOW='\033[1;33m'
NC='\033[0m' # No Color

# Build all three methods
echo -e "${BLUE}Building Method 0 (freq>0)...${NC}"
make clean > /dev/null 2>&1
make ACTIVE_METHOD=0 > /dev/null 2>&1
mv hx370-metrics hx370-method0

echo -e "${BLUE}Building Method 1 (threshold)...${NC}"
make clean > /dev/null 2>&1
make ACTIVE_METHOD=1 > /dev/null 2>&1
mv hx370-metrics hx370-method1

echo -e "${BLUE}Building Method 2 (C-state)...${NC}"
make clean > /dev/null 2>&1
make ACTIVE_METHOD=2 > /dev/null 2>&1
mv hx370-metrics hx370-method2

echo ""
echo "================================================"
echo "Testing at IDLE (wait 5 seconds for system to settle)..."
echo "================================================"
sleep 5

echo ""
echo -e "${YELLOW}Method 0 (freq>0):${NC}"
OUTPUT0=$(./hx370-method0)
echo "  $OUTPUT0"
CORES0=$(echo "$OUTPUT0" | grep -oP '^\d+' || echo "?")
echo -e "  Active cores: ${GREEN}${CORES0}${NC}"

echo ""
echo -e "${YELLOW}Method 1 (threshold):${NC}"
OUTPUT1=$(./hx370-method1)
echo "  $OUTPUT1"
CORES1=$(echo "$OUTPUT1" | grep -oP '^\d+' || echo "?")
echo -e "  Active cores: ${GREEN}${CORES1}${NC}"

echo ""
echo -e "${YELLOW}Method 2 (C-state):${NC}"
OUTPUT2=$(./hx370-method2)
echo "  $OUTPUT2"
CORES2=$(echo "$OUTPUT2" | grep -oP '^\d+' || echo "?")
echo -e "  Active cores: ${GREEN}${CORES2}${NC}"

echo ""
echo "================================================"
echo "Testing under LOAD (compiling kernel module)..."
echo "================================================"
echo "Starting background load..."

# Create some CPU load
(for i in {1..12}; do
    yes > /dev/null &
done)
LOAD_PIDS=$!

sleep 2

echo ""
echo -e "${YELLOW}Method 0 (freq>0):${NC}"
OUTPUT0=$(./hx370-method0)
echo "  $OUTPUT0"
CORES0=$(echo "$OUTPUT0" | grep -oP '^\d+' || echo "?")
echo -e "  Active cores: ${GREEN}${CORES0}${NC}"

echo ""
echo -e "${YELLOW}Method 1 (threshold):${NC}"
OUTPUT1=$(./hx370-method1)
echo "  $OUTPUT1"
CORES1=$(echo "$OUTPUT1" | grep -oP '^\d+' || echo "?")
echo -e "  Active cores: ${GREEN}${CORES1}${NC}"

echo ""
echo -e "${YELLOW}Method 2 (C-state):${NC}"
OUTPUT2=$(./hx370-method2)
echo "  $OUTPUT2"
CORES2=$(echo "$OUTPUT2" | grep -oP '^\d+' || echo "?")
echo -e "  Active cores: ${GREEN}${CORES2}${NC}"

# Kill background load
pkill -P $$ yes > /dev/null 2>&1 || true
killall yes > /dev/null 2>&1 || true

echo ""
echo "================================================"
echo "Performance Comparison"
echo "================================================"

if command -v hyperfine > /dev/null 2>&1; then
    echo ""
    echo "Benchmarking all three methods..."
    hyperfine --warmup 10 --runs 50 \
        --export-markdown method-comparison.md \
        './hx370-method0' \
        './hx370-method1' \
        './hx370-method2'
    
    echo ""
    cat method-comparison.md
else
    echo "Install hyperfine for performance benchmarks: cargo install hyperfine"
fi

echo ""
echo "================================================"
echo "System State Analysis"
echo "================================================"

echo ""
echo "Current CPU frequencies:"
for cpu in /sys/devices/system/cpu/cpu[0-9]*; do
    cpu_num=$(basename "$cpu" | grep -oP '\d+')
    if [ -f "$cpu/online" ]; then
        online=$(cat "$cpu/online" 2>/dev/null || echo "1")
    else
        online="1"
    fi
    
    if [ "$online" = "1" ]; then
        freq=$(cat "$cpu/cpufreq/scaling_cur_freq" 2>/dev/null || echo "0")
        freq_mhz=$((freq / 1000))
        
        # Try to get C-state
        cstate="?"
        if [ -f "$cpu/cpuidle/state0/time" ]; then
            c0_time=$(cat "$cpu/cpuidle/state0/time")
            c2_time=$(cat "$cpu/cpuidle/state2/time" 2>/dev/null || echo "0")
            if [ "$c0_time" -gt "$c2_time" ]; then
                cstate="C0 (active)"
            else
                cstate="C2+ (idle)"
            fi
        fi
        
        if [ "$freq_mhz" -gt 1400 ]; then
            echo -e "  CPU $cpu_num: ${GREEN}${freq_mhz} MHz${NC} (online, $cstate)"
        elif [ "$freq_mhz" -gt 0 ]; then
            echo -e "  CPU $cpu_num: ${YELLOW}${freq_mhz} MHz${NC} (online, $cstate)"
        else
            echo "  CPU $cpu_num: 0 MHz (online, deep sleep)"
        fi
    else
        echo "  CPU $cpu_num: offline"
    fi
done

echo ""
echo "================================================"
echo "Recommendation"
echo "================================================"
echo ""
echo "For most users:"
echo "  • Method 1 (threshold) - RECOMMENDED"
echo "    ✓ Fast (same as Method 0)"
echo "    ✓ Accurate (filters idle cores)"
echo "    ✓ Semantically meaningful"
echo ""
echo "Choose Method 0 if:"
echo "  • You want absolute fastest performance"
echo "  • You care about scheduler availability"
echo ""
echo "Choose Method 2 if:"
echo "  • You need perfect accuracy"
echo "  • Extra 50-100μs latency is acceptable"
echo ""

# Cleanup
make clean > /dev/null 2>&1
rm -f hx370-method0 hx370-method1 hx370-method2

echo "Test complete!"
