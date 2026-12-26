# Nemesis C++17 build. Dependencies must already be installed; no network fetches.
.DEFAULT_GOAL := all

CPPFLAGS += -pthread
NEMESIS_FLAGS ?= -g -O2 -Wall -Wextra -Werror -std=c++17
NEMESIS_SRC = src/telemetry.cpp src/balancer.cpp src/config.cpp src/http.cpp src/proxy.cpp src/main.cpp
NEMESIS_HEADERS = $(wildcard src/*.hpp)
NEMESIS_BIN ?= nemesis

SPINNER_CHARS := ⠋ ⠙ ⠹ ⠸ ⠼ ⠴ ⠦ ⠧ ⠇ ⠏

define run-with-spinner
	@printf "⏳ $(1) "
	@bash -c ' \
		trap "tput cnorm 2>/dev/null || true" EXIT; \
		tput civis 2>/dev/null || true; \
		spin=(⠋ ⠙ ⠹ ⠸ ⠼ ⠴ ⠦ ⠧ ⠇ ⠏); \
		i=0; \
		($(2)) & \
		pid=$$!; \
		while kill -0 $$pid 2>/dev/null; do \
			printf "\\r\\033[K%s" "$${spin[i]}"; \
			i=$$(( (i + 1) % $${#spin[@]} )); \
			sleep 0.1; \
		done; \
		wait $$pid; \
		status=$$?; \
		if [ $$status -eq 0 ]; then \
			printf "\\r\\033[K✅ $(1) - Done!\\n"; \
		else \
			printf "\\r\\033[K❌ $(1) - Failed!\\n"; \
			exit $$status; \
		fi \
	'
endef

all:
	$(call run-with-spinner,Building $(NEMESIS_BIN),$(MAKE) --no-print-directory $(NEMESIS_BIN))

$(NEMESIS_BIN): $(NEMESIS_SRC) $(NEMESIS_HEADERS)
	@$(CXX) $(CPPFLAGS) $(NEMESIS_FLAGS) $(NEMESIS_SRC) $(LDFLAGS) -o $@

tests/unit: tests/balancer_tests.hpp tests/unit.cpp src/balancer.cpp src/config.cpp src/http.cpp $(NEMESIS_HEADERS)
	$(CXX) $(CPPFLAGS) $(NEMESIS_FLAGS) -I src tests/unit.cpp src/balancer.cpp src/config.cpp src/http.cpp $(LDFLAGS) -o $@

test-unit: $(NEMESIS_BIN) tests/unit
	./tests/unit
	python3 tests/integration.py ./$(NEMESIS_BIN) --config-only

test: test-unit
	python3 tests/integration.py ./$(NEMESIS_BIN)

sanitize:
	$(MAKE) NEMESIS_BIN=nemesis-san NEMESIS_FLAGS='-g -O1 -Wall -Wextra -Werror -std=c++17 -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie -no-pie' nemesis-san
	$(CXX) $(CPPFLAGS) -g -O1 -std=c++17 -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie -no-pie -I src tests/unit.cpp src/balancer.cpp src/config.cpp src/http.cpp $(LDFLAGS) -o tests/unit-san
	./tests/unit-san
	python3 tests/integration.py ./nemesis-san

.PHONY: test-unit test sanitize

clean:
	rm -f tests/unit tests/unit-san tests/benchmark-proxy
	rm -rf tests/__pycache__

fclean: clean
	rm -f $(NEMESIS_BIN) nemesis nemesis-san

re:
	$(MAKE) fclean
	$(MAKE) all

.PHONY: all clean fclean re

.PHONY: benchmark
benchmark: tests/benchmark-proxy
	python3 tests/benchmark.py ./tests/benchmark-proxy

tests/benchmark-proxy: tests/benchmark_policy.cpp $(NEMESIS_SRC) $(NEMESIS_HEADERS)
	$(CXX) $(CPPFLAGS) $(NEMESIS_FLAGS) -DNEMESIS_BENCHMARK -I src $(NEMESIS_SRC) tests/benchmark_policy.cpp $(LDFLAGS) -o $@

.PHONY: dashboard
dashboard:
	python3 dashboard/serve.py
