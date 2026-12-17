# Top-level commands. Everything runs from the repository root; Python comes from .venv (see README).
# Recipes are plain shell so that each step can also be copied and run by hand.

PY      := .venv/bin/python
CMAKE   := .venv/bin/cmake
NINJA   := .venv/bin/ninja
BUILD   := build-main
RUN_ID  ?= $(shell date -u +%Y%m%d-%H%M%S)

.PHONY: help build test test-cpp test-py asan tsan data synthetic demo prepare gate1 final paper dashboard clean-agent-builds

help:
	@echo "build        Release build of every program, test and benchmark ($(BUILD)/)"
	@echo "test         C++ tests (ctest) and Python tests (pytest)"
	@echo "asan, tsan   tests under AddressSanitizer+UBSan, or ThreadSanitizer"
	@echo "data         download and convert the 20 research days (7 GB of event logs)"
	@echo "synthetic    write a 2-hour invented dataset to data/synthetic (no download needed)"
	@echo "demo         backtest on the synthetic dataset with configs/examples/synthetic_demo.ini"
	@echo "prepare      feature dumps and probe runs for the training and validation periods"
	@echo "gate1        fit on training, gate 1 on validation for H1, H2, H3a, H3b"
	@echo "final        open the locked test period ONCE: make final REASON='...'"
	@echo "paper        paper session on live public data: make paper DURATION=600"
	@echo "dashboard    operator dashboard on http://127.0.0.1:8787 for the runs/ directory"

build:
	$(CMAKE) -S . -B $(BUILD) -G Ninja -DCMAKE_MAKE_PROGRAM=$(NINJA) -DCMAKE_BUILD_TYPE=Release
	$(NINJA) -C $(BUILD)

test: test-cpp test-py

test-cpp: build
	cd $(BUILD) && PATH=$(CURDIR)/.venv/bin:$$PATH ctest --output-on-failure

test-py:
	$(PY) -m pytest

asan:
	$(CMAKE) -S . -B build-asan -G Ninja -DCMAKE_MAKE_PROGRAM=$(NINJA) -DCMAKE_BUILD_TYPE=RelWithDebInfo -DHFT_SANITIZE=address,undefined
	$(NINJA) -C build-asan
	cd build-asan && PATH=$(CURDIR)/.venv/bin:$$PATH ctest --output-on-failure

tsan:
	$(CMAKE) -S . -B build-tsan -G Ninja -DCMAKE_MAKE_PROGRAM=$(NINJA) -DCMAKE_BUILD_TYPE=RelWithDebInfo -DHFT_SANITIZE=thread
	$(NINJA) -C build-tsan
	cd build-tsan && PATH=$(CURDIR)/.venv/bin:$$PATH ctest --output-on-failure

data: build
	$(PY) scripts/fetch_data.py --start 2026-11-25 --days 20

synthetic: build
	$(BUILD)/synth --config configs/backtest.ini --out data/synthetic --date 2026-01-01 --hours 2

demo: synthetic
	$(BUILD)/backtest --config configs/examples/synthetic_demo.ini --run-dir runs/$(RUN_ID)-demo

prepare: build
	$(PY) -m research.experiments.prepare train
	$(PY) -m research.experiments.prepare valid

gate1:
	$(PY) -m research.experiments.pretest
	$(PY) -m research.experiments.forecast fit
	$(PY) -m research.experiments.forecast evaluate valid
	$(PY) -m research.experiments.fills fit
	$(PY) -m research.experiments.fills evaluate valid
	$(PY) -m research.experiments.policies calibrate
	$(PY) -m research.experiments.policies gate1

final:
	@test -n "$(REASON)" || { echo "REASON is required: the opening is recorded and can be done once"; exit 2; }
	$(PY) -m research.experiments.final --reason "$(REASON)"

DURATION ?= 600
paper: build
	$(BUILD)/paper --config configs/paper.ini --run-dir runs/$(RUN_ID)-paper --duration-s $(DURATION)

dashboard:
	$(PY) dashboard/server.py --runs runs

# Build directories left behind by the parallel development agents; $(BUILD) is the only one in use.
clean-agent-builds:
	rm -rf build build-data build-net build-oms build-risk build-sim build-check
