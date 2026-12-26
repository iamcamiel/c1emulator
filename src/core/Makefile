# Copyright (c) 2026 Camiel Vanderhoeven
# SPDX-License-Identifier: GPL-3.0-or-later
# Module purpose: Convenience entry point for shared emulator core builds.
# Structure: The all and test targets delegate compilation and smoke testing to
# src/native/build.py, avoiding a second platform-specific source list.
# Shared core is compiled through the same recipe on all hosts.
ROOT := ../..
PYTHON ?= python3
.DEFAULT_GOAL := all
.PHONY: all test
all:
	$(PYTHON) $(ROOT)/src/native/build.py
test:
	$(PYTHON) $(ROOT)/src/native/build.py --test
	sh $(ROOT)/tests/test-jp-fp.sh
	sh $(ROOT)/tests/test-timer-f1.sh
