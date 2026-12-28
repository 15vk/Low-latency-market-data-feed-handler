# Low-latency market-data pipeline - build, test, benchmark, and produce every result file.
#
#   make              build everything into build/
#   make test         unit + randomized + differential tests (ASan/UBSan), Python tests, optimized thread tests
#   make tsan         ThreadSanitizer on the ring tests and on the whole pipeline; also proves TSan catches a deliberately broken ring
#   make bench        the three micro-benchmarks (parser, order book, queues)
#   make results      THE ONE COMMAND: tests + tsan + all benchmarks + pipeline runs + UDP demo + plots + summary into results/
#   make results QUICK=1   same, with smaller sizes (about 1 minute) for a smoke test
#   make udp          live demo only: Python replays over UDP, C++ receives
#   make flame        perf flame graph (needs perf; see README)
#   make clean
#
# Override anything on the command line, e.g.  make results CXX=clang++ ARCH=  (ARCH= removes -march=native)

CXX      ?= g++
ARCH     ?= -march=native
STD      := -std=c++20
WARN     := -Wall -Wextra
INC      := -Iinclude
OPT      := -O2 -DNDEBUG $(ARCH)
FLAGS    := $(STD) $(OPT)
LDLIBS   := -pthread
BUILD    := build
RESULTS  := results
HDRS     := $(wildcard include/*.hpp)
PY       ?= python3

# sizes (QUICK=1 shrinks them)
ifdef QUICK
TP_EVENTS     ?= 1500000
TP_RUNS       ?= 3
LAT_EVENTS    ?= 600000
CO_EVENTS     ?= 600000
LADDER_EVENTS ?= 500000
LADDER_REPS   ?= 2
BENCH_RING    ?= --items 3000000 --samples 30000 --reps 3
BENCH_BOOK    ?= --ops 400000 --reps 3
UDP_EVENTS    ?= 300000
else
TP_EVENTS     ?= 6000000
TP_RUNS       ?= 5
LAT_EVENTS    ?= 3000000
CO_EVENTS     ?= 1500000
LADDER_EVENTS ?= 2000000
LADDER_REPS   ?= 3
BENCH_RING    ?= --items 20000000 --samples 200000 --reps 5
BENCH_BOOK    ?= --ops 1000000 --reps 5
UDP_EVENTS    ?= 1000000
endif
LAT_RATE      ?= 100000
LADDER_RATE   ?= 100000
QA_RUNS       ?= 3

# ThreadSanitizer needs a predictable address layout; on WSL2/newer kernels `setarch -R` (no ASLR) fixes "unexpected memory mapping".
SETARCH := $(shell setarch $$(uname -m) -R true >/dev/null 2>&1 && echo "setarch $$(uname -m) -R")

.PHONY: all test py-test tsan tsan-negative bench results clean udp flame help
.NOTPARALLEL:

all: $(BUILD)/pipeline $(BUILD)/mdtool $(BUILD)/bench_book $(BUILD)/bench_ring $(BUILD)/bench_feed

help:
	sed -n '1,14p' Makefile

$(BUILD):
	mkdir -p $(BUILD)

# ---------------------------------------------------------------- optimized binaries
$(BUILD)/pipeline: src/pipeline.cpp $(HDRS) | $(BUILD)
	$(CXX) $(FLAGS) $(WARN) $(INC) -DBUILD_FLAGS='"$(FLAGS)"' $< -o $@ $(LDLIBS)
$(BUILD)/mdtool: src/mdtool.cpp $(HDRS) | $(BUILD)
	$(CXX) $(FLAGS) $(WARN) $(INC) $< -o $@
$(BUILD)/bench_book: bench/bench_book.cpp $(HDRS) | $(BUILD)
	$(CXX) $(FLAGS) $(WARN) $(INC) -DBUILD_FLAGS='"$(FLAGS)"' $< -o $@ $(LDLIBS)
$(BUILD)/bench_ring: bench/bench_ring.cpp $(HDRS) | $(BUILD)
	$(CXX) $(FLAGS) $(WARN) $(INC) -DBUILD_FLAGS='"$(FLAGS)"' $< -o $@ $(LDLIBS)
$(BUILD)/bench_feed: tests/test_feed.cpp $(HDRS) | $(BUILD)
	$(CXX) $(FLAGS) $(WARN) $(INC) -DBENCH $< -o $@
# frame pointers + debug info so perf can unwind stacks
$(BUILD)/pipeline_prof: src/pipeline.cpp $(HDRS) | $(BUILD)
	$(CXX) $(FLAGS) -g -fno-omit-frame-pointer $(WARN) $(INC) -DBUILD_FLAGS='"$(FLAGS) -g -fno-omit-frame-pointer"' $< -o $@ $(LDLIBS)

# ---------------------------------------------------------------- test binaries
SAN := -fsanitize=address,undefined -fno-sanitize-recover=undefined
$(BUILD)/test_feed_asan: tests/test_feed.cpp $(HDRS) | $(BUILD)
	$(CXX) $(STD) -O1 -g $(SAN) $(WARN) $(INC) $< -o $@
$(BUILD)/test_order_book_asan: tests/test_order_book.cpp $(HDRS) tests/check.hpp | $(BUILD)
	$(CXX) $(STD) -O1 -g $(SAN) $(WARN) $(INC) -Itests $< -o $@
$(BUILD)/test_spsc_asan: tests/test_spsc.cpp $(HDRS) tests/check.hpp | $(BUILD)
	$(CXX) $(STD) -O1 -g $(SAN) $(WARN) $(INC) -Itests $< -o $@ $(LDLIBS)
$(BUILD)/test_spsc_o2: tests/test_spsc.cpp $(HDRS) tests/check.hpp | $(BUILD)
	$(CXX) $(FLAGS) $(WARN) $(INC) -Itests $< -o $@ $(LDLIBS)
$(BUILD)/test_order_book_o2: tests/test_order_book.cpp $(HDRS) tests/check.hpp | $(BUILD)
	$(CXX) $(FLAGS) $(WARN) $(INC) -Itests $< -o $@
$(BUILD)/test_spsc_tsan: tests/test_spsc.cpp $(HDRS) tests/check.hpp | $(BUILD)
	$(CXX) $(STD) -O1 -g -fsanitize=thread $(WARN) $(INC) -Itests $< -o $@ $(LDLIBS)
$(BUILD)/test_spsc_broken_tsan: tests/test_spsc.cpp $(HDRS) tests/check.hpp | $(BUILD)
	$(CXX) $(STD) -O1 -g -fsanitize=thread -DBROKEN_ORDERING $(INC) -Itests $< -o $@ $(LDLIBS)
$(BUILD)/pipeline_tsan: src/pipeline.cpp $(HDRS) | $(BUILD)
	$(CXX) $(STD) -O1 -g -fsanitize=thread $(WARN) $(INC) $< -o $@ $(LDLIBS)

# ---------------------------------------------------------------- tests
test: $(BUILD)/test_feed_asan $(BUILD)/test_order_book_asan $(BUILD)/test_spsc_asan $(BUILD)/test_spsc_o2 $(BUILD)/test_order_book_o2 $(BUILD)/mdtool $(BUILD)/pipeline
	./$(BUILD)/test_feed_asan
	./$(BUILD)/test_order_book_asan
	./$(BUILD)/test_spsc_asan
	./$(BUILD)/test_order_book_o2
	./$(BUILD)/test_spsc_o2
	$(MAKE) --no-print-directory py-test

py-test: $(BUILD)/mdtool $(BUILD)/pipeline
	BUILD_DIR=$(abspath $(BUILD)) $(PY) -m unittest discover -s tests -p 'test_tools.py' -v 2>&1 | tail -30

tsan: $(BUILD)/test_spsc_tsan $(BUILD)/pipeline_tsan $(BUILD)/test_spsc_broken_tsan
	@echo "== ThreadSanitizer: ring tests"; $(SETARCH) ./$(BUILD)/test_spsc_tsan
	@echo "== ThreadSanitizer: full pipeline, all three queues"
	@for q in spsc mutex cv; do $(SETARCH) ./$(BUILD)/pipeline_tsan --events 300000 --rate 0 --queue $$q --quiet --no-pin --warmup 100 || exit 1; echo "  pipeline[$$q] under TSan: no race reported"; done
	@echo PIPELINE_TSAN_OK
	@$(MAKE) --no-print-directory tsan-negative

# The relaxed-ordering ring MUST be flagged. If TSan stayed silent, the clean runs above would prove nothing.
tsan-negative: $(BUILD)/test_spsc_broken_tsan
	@echo "== ThreadSanitizer on a ring built with relaxed memory orders (a race is EXPECTED)"
	@$(SETARCH) ./$(BUILD)/test_spsc_broken_tsan > $(BUILD)/broken_tsan.out 2>&1 || true
	@if grep -q "ThreadSanitizer: data race" $(BUILD)/broken_tsan.out; then echo "  TSan reported the race, as it must. NEGATIVE_OK"; else echo "  TSan did NOT report a race: the TSan checks are not trustworthy here"; exit 1; fi

# ---------------------------------------------------------------- benchmarks
bench: all
	mkdir -p $(RESULTS)
	./$(BUILD)/bench_feed | tee $(RESULTS)/parser_bench.txt
	./$(BUILD)/bench_book --out $(RESULTS)/book.json $(BENCH_BOOK)
	./$(BUILD)/bench_ring --out $(RESULTS)/ring.json $(BENCH_RING)

# ---------------------------------------------------------------- the pipeline runs
results-throughput: $(BUILD)/pipeline
	@echo "== whole pipeline, unpaced: $(TP_RUNS) runs of $(TP_EVENTS) events"
	@for i in $$(seq 1 $(TP_RUNS)); do ./$(BUILD)/pipeline --events $(TP_EVENTS) --rate 0 --quiet --label throughput --out $(RESULTS)/throughput_run$$i.json || exit 1; done
	@echo "== queue/book ablation, unpaced: $(QA_RUNS) runs each"
	@for q in spsc mutex cv; do for b in v2 v1; do for i in $$(seq 1 $(QA_RUNS)); do ./$(BUILD)/pipeline --events $$(( $(TP_EVENTS) / 2 )) --rate 0 --queue $$q --book $$b --quiet --label qa --out $(RESULTS)/qa_$${q}_$${b}_r$$i.json || exit 1; done; done; done
	$(PY) tools/collect.py ablation $(RESULTS)

results-latency: $(BUILD)/pipeline
	@echo "== latency: paced replay at $(LAT_RATE) packets/s"
	./$(BUILD)/pipeline --events $(LAT_EVENTS) --rate $(LAT_RATE) --label latency --out $(RESULTS)/pipeline_latency.json --hist $(RESULTS)/pipeline_latency.hist.csv --samples $(RESULTS)/pipeline_latency.samples.csv
	@echo "== coordinated omission demo: tiny ring + injected 3 ms stalls"
	./$(BUILD)/pipeline --events $(CO_EVENTS) --rate $(LAT_RATE) --ring 64 --stall-every 10000 --stall-us 3000 --label co-demo --quiet --out $(RESULTS)/co_demo.json --hist $(RESULTS)/co_demo.hist.csv
	@$(PY) -c "import json;j=json.load(open('$(RESULTS)/co_demo.json'))['latency'];a,b=j['e2e'],j['e2e_intended'];print('  naive p99 %.1f us | corrected p99 %.1f us | naive p99.9 %.1f us | corrected p99.9 %.1f us'%(a['p99_ns']/1e3,b['p99_ns']/1e3,a['p99_9_ns']/1e3,b['p99_9_ns']/1e3))"

# each step adds ONE optimisation to the previous one
results-ladder: $(BUILD)/pipeline
	@echo "== optimisation ladder: $(LADDER_REPS) paced runs per step"
	@for i in $$(seq 1 $(LADDER_REPS)); do \
		./$(BUILD)/pipeline --events $(LADDER_EVENTS) --rate $(LADDER_RATE) --queue cv    --book v1 --no-pin --quiet --label ladder0 --out $(RESULTS)/ladder_0_r$$i.json || exit 1; \
		./$(BUILD)/pipeline --events $(LADDER_EVENTS) --rate $(LADDER_RATE) --queue mutex --book v1          --quiet --label ladder1 --out $(RESULTS)/ladder_1_r$$i.json || exit 1; \
		./$(BUILD)/pipeline --events $(LADDER_EVENTS) --rate $(LADDER_RATE) --queue spsc  --book v1          --quiet --label ladder2 --out $(RESULTS)/ladder_2_r$$i.json || exit 1; \
		./$(BUILD)/pipeline --events $(LADDER_EVENTS) --rate $(LADDER_RATE) --queue spsc  --book v2          --quiet --label ladder3 --out $(RESULTS)/ladder_3_r$$i.json || exit 1; done
	$(PY) tools/collect.py ladder $(RESULTS)

udp: $(BUILD)/pipeline
	EVENTS=$(UDP_EVENTS) scripts/udp_demo.sh $(BUILD) $(RESULTS)

flame: $(BUILD)/pipeline_prof
	scripts/flamegraph.sh $(BUILD) $(RESULTS)

# ---------------------------------------------------------------- everything
results: all
	mkdir -p $(RESULTS) data
	@find $(RESULTS) -maxdepth 1 -type f \( -name '*.json' -o -name '*.csv' -o -name '*.png' -o -name '*.log' -o -name '*.md' -o -name '*.txt' \) -delete
	scripts/env.sh > $(RESULTS)/environment.txt
	@echo "== tests"
	$(MAKE) --no-print-directory test 2>&1 | tee $(RESULTS)/tests.log | tail -45
	@! grep -q "FAILED" $(RESULTS)/tests.log
	@echo "== ThreadSanitizer"
	$(MAKE) --no-print-directory tsan 2>&1 | tee $(RESULTS)/tsan.log | tail -12
	@grep -q PIPELINE_TSAN_OK $(RESULTS)/tsan.log && grep -q NEGATIVE_OK $(RESULTS)/tsan.log
	@echo "== benchmarks"
	$(MAKE) --no-print-directory bench
	$(MAKE) --no-print-directory results-throughput
	$(MAKE) --no-print-directory results-latency
	$(MAKE) --no-print-directory results-ladder
	@echo "== live UDP run (Python sender -> C++ receiver)"
	$(MAKE) --no-print-directory udp
	$(PY) tools/plot.py $(RESULTS)
	$(PY) tools/collect.py summary $(RESULTS)
	@echo; echo "DONE. Read $(RESULTS)/SUMMARY.md and $(RESULTS)/cv_numbers.md; plots are the .png files in $(RESULTS)/."

clean:
	rm -rf $(BUILD)
