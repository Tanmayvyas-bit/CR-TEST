CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter
CAPTURE  ?= ../../substation_1_data (6).csv

BINARIES = test_wire_format test_ota_logic

.PHONY: test clean

test: $(BINARIES)
	./test_wire_format "$(CAPTURE)"
	@echo
	./test_ota_logic
	@echo
	@command -v node >/dev/null && node semver_parity.js || \
		echo "SKIP  semver_parity.js (node not installed)"

test_wire_format: test_wire_format.cpp ../dtms/measurement.h ../dtms/ct_scale.h ../dtms/wire_format.h
	$(CXX) $(CXXFLAGS) -o $@ test_wire_format.cpp

test_ota_logic: test_ota_logic.cpp ../dtms/ota_logic.h
	$(CXX) $(CXXFLAGS) -o $@ test_ota_logic.cpp

clean:
	rm -f $(BINARIES)
