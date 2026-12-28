#!/usr/bin/env bash
# Print the facts a benchmark number depends on.
echo "date:        $(date -u +%FT%TZ)"
echo "host:        $(uname -a)"
echo "cpu:         $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ //')"
echo "cpus online: $(nproc)"
lscpu 2>/dev/null | grep -E "Thread|Core|Socket|L1d|L2|L3|Hypervisor|Virtualization" | sed 's/^/             /'
echo "vm:          $(grep -q ' hypervisor' /proc/cpuinfo && echo 'yes (virtual machine)' || echo 'no (bare metal)')"
echo "governor:    $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null || echo 'not exposed')"
echo "compiler:    $(${CXX:-g++} --version | head -1)"
echo "python:      $(python3 --version 2>&1)"
echo "wsl:         $(grep -qi microsoft /proc/version && echo yes || echo no)"
echo "perf:        $(command -v perf >/dev/null && echo available || echo 'not installed')"
