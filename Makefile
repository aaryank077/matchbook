CC      ?= cc
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror
CPPFLAGS = -Iinclude -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE
# AddressSanitizer crashes on startup with some macOS toolchains, so macOS defaults
# to UBSan only. CI (Linux) runs both. Override with: make test SANITIZERS=address,undefined
ifeq ($(shell uname -s),Darwin)
SANITIZERS ?= undefined
else
SANITIZERS ?= address,undefined
endif
SAN      = -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=$(SANITIZERS) -fno-sanitize-recover=all -fno-omit-frame-pointer

LIB_SRC = src/book.c src/pool.c src/idmap.c src/journal.c src/ifile.c src/snapshot.c src/segcache.c src/wal.c
HDRS    = $(wildcard include/*.h) $(wildcard src/*.h)

# C++ feed handler (cpp/). GoogleTest comes from Homebrew on macOS
# (brew install googletest) and from libgtest-dev's default paths on Linux.
CXX      ?= c++
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror
CXXSAN    = -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=$(SANITIZERS) -fno-sanitize-recover=all -fno-omit-frame-pointer
CXXINC    = -Icpp -Iinclude
CPP_HDRS  = $(wildcard cpp/*/*.hpp)
LIB_OBJ   = $(LIB_SRC:src/%.c=build/obj/%.o)
LIB_OBJ_SAN = $(LIB_SRC:src/%.c=build/obj-san/%.o)
LIB_OBJ_TSAN = $(LIB_SRC:src/%.c=build/obj-tsan/%.o)
TSAN      = -O1 -g -fsanitize=thread -fno-omit-frame-pointer
FIXTURE   = tests/data/12302019-TWTR-GILD-to-0951.itch.gz
GTEST_PREFIX ?= $(shell brew --prefix googletest 2>/dev/null)
GTEST     = $(if $(GTEST_PREFIX),-I$(GTEST_PREFIX)/include -L$(GTEST_PREFIX)/lib) -lgtest_main -lgtest -pthread

.PHONY: all test fuzz bench analyze itch-test itch-replay-test replay-test features-test analysis-test tsan serve serve-test clean

all: build/matchbook build/bench build/itch_stats build/itch_replay build/itch_features

build:
	mkdir -p build

build/matchbook: src/main.c $(LIB_SRC) $(HDRS) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ src/main.c $(LIB_SRC)

build/bench: src/bench.c $(LIB_SRC) $(HDRS) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ src/bench.c $(LIB_SRC)

# Unit tests and the fuzz binary are built with sanitizers (see SANITIZERS above).
build/test: tests/test_main.c $(LIB_SRC) $(HDRS) | build
	$(CC) $(CPPFLAGS) $(SAN) -o $@ tests/test_main.c $(LIB_SRC)

build/matchbook-san: src/main.c $(LIB_SRC) $(HDRS) | build
	$(CC) $(CPPFLAGS) $(SAN) -o $@ src/main.c $(LIB_SRC)

test: build/test
	./build/test

# Differential test: random order flow through the C engine vs. the Python reference model.
fuzz: build/matchbook-san
	python3 tools/fuzz.py --binary build/matchbook-san --runs 300

bench: build/bench
	./build/bench -n 5000000

analyze: build/bench
	./build/bench -n 1000000 --csv build/latency.csv
	python3 analysis/latency.py build/latency.csv --plot build/latency.png

build/obj/%.o: src/%.c $(HDRS) | build
	mkdir -p build/obj
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

build/obj-san/%.o: src/%.c $(HDRS) | build
	mkdir -p build/obj-san
	$(CC) $(CPPFLAGS) $(SAN) -c -o $@ $<

build/obj-tsan/%.o: src/%.c $(HDRS) | build
	mkdir -p build/obj-tsan
	$(CC) $(CPPFLAGS) -std=c11 -Wall -Wextra -Werror $(TSAN) -c -o $@ $<

build/fixture.itch: $(FIXTURE) | build
	gzip -dc $(FIXTURE) > $@

build/itch_replay: cpp/tools/itch_replay.cpp $(CPP_HDRS) $(LIB_OBJ) | build
	$(CXX) $(CXXINC) $(CXXFLAGS) -o $@ cpp/tools/itch_replay.cpp $(LIB_OBJ)

build/itch_replay-san: cpp/tools/itch_replay.cpp $(CPP_HDRS) $(LIB_OBJ_SAN) | build
	$(CXX) $(CXXINC) $(CXXSAN) -o $@ cpp/tools/itch_replay.cpp $(LIB_OBJ_SAN)

# Rebuild two real books (TWTR, GILD, 2019-12-30 03:04-09:51) under sanitizers,
# require zero invariant violations, and diff every top-of-book change against
# the independent Python model.
# The two-worker pipeline must produce the identical top-of-book file.
itch-replay-test: build/itch_replay-san build/fixture.itch
	./build/itch_replay-san --symbols TWTR,GILD --max-orders 65536 --tob build/fixture-tob.csv build/fixture.itch
	python3 tools/itch_book_reference.py --symbols TWTR,GILD build/fixture.itch --compare build/fixture-tob.csv
	./build/itch_replay-san --symbols TWTR,GILD --max-orders 65536 --threads 2 --tob build/fixture-tob-2.csv build/fixture.itch
	cmp build/fixture-tob.csv build/fixture-tob-2.csv

build/itch_features: cpp/tools/itch_features.cpp $(CPP_HDRS) $(LIB_OBJ) | build
	$(CXX) $(CXXINC) $(CXXFLAGS) -o $@ cpp/tools/itch_features.cpp $(LIB_OBJ)

build/itch_features-san: cpp/tools/itch_features.cpp $(CPP_HDRS) $(LIB_OBJ_SAN) | build
	$(CXX) $(CXXINC) $(CXXSAN) -o $@ cpp/tools/itch_features.cpp $(LIB_OBJ_SAN)

# itch_replay with arbitrary fixed weights for the fixture's two stocks.
build/fixture_weights.hpp: tests/data/fixture_model.json analysis/export_weights.py | build
	python3 analysis/export_weights.py tests/data/fixture_model.json $@

build/itch_replay-fixture-san: cpp/tools/itch_replay.cpp build/fixture_weights.hpp $(CPP_HDRS) $(LIB_OBJ_SAN) | build
	$(CXX) $(CXXINC) -I. -DMB_WEIGHTS_HEADER='"build/fixture_weights.hpp"' $(CXXSAN) -o $@ cpp/tools/itch_replay.cpp $(LIB_OBJ_SAN)

build/features_test: cpp/tests/features_test.cpp $(CPP_HDRS) $(LIB_OBJ_SAN) | build
	$(CXX) $(CXXINC) $(CXXSAN) -o $@ cpp/tests/features_test.cpp $(LIB_OBJ_SAN) $(GTEST)

# Unit tests, then on the fixture: every C++ feature row and probability
# against the Python reference, the cut-the-file leakage check, and identical
# top-of-book files with prediction on (1 and 2 threads) and off. The fixture
# ends at 9:51, so this starts at 9:30 rather than 9:45.
FEATURES_FIXTURE = --symbols TWTR,GILD --from 09:30
features-test: build/features_test build/itch_features-san build/itch_replay-fixture-san build/fixture.itch
	./build/features_test
	mkdir -p build/rows build/pred build/pred-2
	./build/itch_features-san $(FEATURES_FIXTURE) --out build/rows build/fixture.itch
	./build/itch_replay-fixture-san $(FEATURES_FIXTURE) --predict --predictions build/pred --latency --tob build/tob-on.csv build/fixture.itch
	./build/itch_replay-fixture-san $(FEATURES_FIXTURE) --predict --predictions build/pred-2 --threads 2 --tob build/tob-on-2.csv build/fixture.itch
	./build/itch_replay-fixture-san --symbols TWTR,GILD --tob build/tob-off.csv build/fixture.itch
	cmp build/tob-on.csv build/tob-off.csv
	cmp build/tob-on-2.csv build/tob-off.csv
	cmp build/pred/TWTR.pred build/pred-2/TWTR.pred
	cmp build/pred/GILD.pred build/pred-2/GILD.pred
	python3 tools/features_reference.py $(FEATURES_FIXTURE) build/fixture.itch --compare build/rows \
		--cut-check build/itch_features-san --model tests/data/fixture_model.json --predictions build/pred

# Labels, profit arithmetic and bootstrap (needs numpy).
analysis-test:
	python3 analysis/test_dataset.py

build/itch_stats: cpp/tools/itch_stats.cpp $(CPP_HDRS) | build
	$(CXX) $(CXXINC) $(CXXFLAGS) -o $@ cpp/tools/itch_stats.cpp

# ITCH decoder tests, under the same sanitizers as the C tests.
build/itch_test: cpp/tests/itch_test.cpp $(CPP_HDRS) | build
	$(CXX) $(CXXINC) $(CXXSAN) -o $@ cpp/tests/itch_test.cpp $(GTEST)

itch-test: build/itch_test
	./build/itch_test

# Multi-threaded replay: ring, gate, lock ordering, parallel == serial, concurrent snapshots.
build/replay_test: cpp/tests/replay_test.cpp $(CPP_HDRS) $(LIB_OBJ_SAN) | build
	$(CXX) $(CXXINC) $(CXXSAN) -o $@ cpp/tests/replay_test.cpp $(LIB_OBJ_SAN) $(GTEST)

replay-test: build/replay_test build/fixture.itch
	./build/replay_test

# The same tests under ThreadSanitizer (C library included).
build/replay_test-tsan: cpp/tests/replay_test.cpp $(CPP_HDRS) $(LIB_OBJ_TSAN) | build
	$(CXX) $(CXXINC) -std=c++20 -Wall -Wextra -Werror $(TSAN) -o $@ cpp/tests/replay_test.cpp $(LIB_OBJ_TSAN) $(GTEST)

tsan: build/replay_test-tsan build/fixture.itch
	TSAN_OPTIONS=halt_on_error=1 ./build/replay_test-tsan

# Web demo on http://localhost:8080 (set PORT to change it).
serve: build/matchbook
	python3 web/server.py

serve-test: build/matchbook
	python3 web/test_server.py

clean:
	rm -rf build
