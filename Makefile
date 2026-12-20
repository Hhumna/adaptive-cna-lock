CC          := gcc
ADAPT_FLAGS ?=
CFLAGS      := -O2 -Wall -Wextra -pthread -std=c11 -D_GNU_SOURCE -Iinclude $(ADAPT_FLAGS)
LDFLAGS     := -pthread -lnuma

BUILD_DIR := build

COMMON_OBJS := $(BUILD_DIR)/topology.o

LOCK_SRCS  := $(wildcard src/locks/*.c)
LOCK_OBJS  := $(patsubst src/locks/%.c,$(BUILD_DIR)/locks/%.o,$(LOCK_SRCS))

BENCH_OBJS := $(BUILD_DIR)/bench_obj/bench.o \
              $(BUILD_DIR)/bench_obj/stats.o \
              $(BUILD_DIR)/bench_obj/histogram.o

BENCH_BIN   := $(BUILD_DIR)/bench
IPC_BIN     := $(BUILD_DIR)/ipc_bench
DEMO_BIN    := $(BUILD_DIR)/demo_deadlock
TEST_BINS   := $(BUILD_DIR)/test_topology \
               $(BUILD_DIR)/test_counter \
               $(BUILD_DIR)/test_mutex_exclusion

HEADERS    := $(wildcard include/*.h)
BENCH_HDRS := $(wildcard src/bench/*.h)

.PHONY: all test bench ipc debug-demo clean

all: $(BENCH_BIN) $(IPC_BIN) $(DEMO_BIN) $(TEST_BINS)

$(BUILD_DIR) $(BUILD_DIR)/locks $(BUILD_DIR)/bench_obj:
	mkdir -p $@

$(BUILD_DIR)/topology.o: src/topology.c $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/lock_debug.o: src/lock_debug.c $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/locks/%.o: src/locks/%.c $(HEADERS) | $(BUILD_DIR)/locks
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/bench_obj/%.o: src/bench/%.c $(HEADERS) $(BENCH_HDRS) | $(BUILD_DIR)/bench_obj
	$(CC) $(CFLAGS) -c $< -o $@

$(BENCH_BIN): $(BENCH_OBJS) $(LOCK_OBJS) $(COMMON_OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(IPC_BIN): $(BUILD_DIR)/bench_obj/ipc_bench.o $(BUILD_DIR)/bench_obj/stats.o $(BUILD_DIR)/bench_obj/histogram.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS) -lrt

$(DEMO_BIN): tests/demo_deadlock.c $(BUILD_DIR)/lock_debug.o $(LOCK_OBJS) $(COMMON_OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_topology: tests/test_topology.c $(COMMON_OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_counter: tests/test_counter.c $(LOCK_OBJS) $(COMMON_OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_mutex_exclusion: tests/test_mutex_exclusion.c $(LOCK_OBJS) $(COMMON_OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

test: $(TEST_BINS)
	./$(BUILD_DIR)/test_topology
	./$(BUILD_DIR)/test_counter pthread 4 200000
	./$(BUILD_DIR)/test_counter pthread 12 200000
	./$(BUILD_DIR)/test_counter tas 4 200000
	./$(BUILD_DIR)/test_counter tas 12 200000
	./$(BUILD_DIR)/test_counter ticket 4 200000
	./$(BUILD_DIR)/test_counter ticket 12 200000
	./$(BUILD_DIR)/test_counter mcs 2 200000
	./$(BUILD_DIR)/test_counter mcs 4 200000
	./$(BUILD_DIR)/test_counter mcs 8 200000
	./$(BUILD_DIR)/test_counter mcs 12 200000
	./$(BUILD_DIR)/test_counter mcs 16 500
	./$(BUILD_DIR)/test_counter cna 2 200000
	./$(BUILD_DIR)/test_counter cna 4 200000
	./$(BUILD_DIR)/test_counter cna 8 200000
	./$(BUILD_DIR)/test_counter cna 12 200000
	./$(BUILD_DIR)/test_counter cna 16 500
	./$(BUILD_DIR)/test_counter cna 32 200
	./$(BUILD_DIR)/test_counter adaptive_cna 2 200000
	./$(BUILD_DIR)/test_counter adaptive_cna 4 200000
	./$(BUILD_DIR)/test_counter adaptive_cna 8 200000
	./$(BUILD_DIR)/test_counter adaptive_cna 12 200000
	./$(BUILD_DIR)/test_counter adaptive_cna 16 500
	./$(BUILD_DIR)/test_counter adaptive_cna 32 200
	./$(BUILD_DIR)/test_mutex_exclusion

bench: $(BENCH_BIN)
	./$(BENCH_BIN) --lock mcs --threads 4 --cs 100 --ncs 100 --duration 1 --runs 1 --warmup 0.2

ipc: $(IPC_BIN)
	./$(IPC_BIN) --lock pthread --procs 8 --verify 100000
	./$(IPC_BIN) --lock tas --procs 8 --verify 100000
	./$(IPC_BIN) --lock ticket --procs 8 --verify 100000
	./$(IPC_BIN) --lock mcs --procs 8 --verify 100000
	./$(IPC_BIN) --lock cna --procs 8 --verify 100000
	./$(IPC_BIN) --lock adaptive_cna --procs 8 --verify 100000

debug-demo: $(DEMO_BIN)
	@echo "=== 1. Plain AdaptiveCNA (expects deadlock / timeout exit=124) ==="
	-timeout 1 ./$(DEMO_BIN) plain; echo "plain exit=$$?"
	@echo "=== 2. Lock-order cycle detector ==="
	./$(DEMO_BIN) detect
	@echo "=== 3. Trylock-with-timeout avoidance ==="
	./$(DEMO_BIN) timeout

clean:
	rm -rf $(BUILD_DIR)
