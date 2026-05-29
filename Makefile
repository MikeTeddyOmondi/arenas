CC      = gcc
ZIG     = zig cc
CFLAGS  = -Wall -Wextra -pthread
BIN     = bin
SRC     = examples/http.c

.PHONY: all gcc zig both clean run run-zig test

all: gcc

$(BIN):
	mkdir -p $(BIN)

gcc: $(BIN)
	$(CC) $(CFLAGS) -o $(BIN)/http_server $(SRC)

zig: $(BIN)
	$(ZIG) $(CFLAGS) -o $(BIN)/http_server $(SRC)

both: $(BIN)
	$(CC)  $(CFLAGS) -o $(BIN)/http_server_gcc $(SRC)
	$(ZIG) $(CFLAGS) -o $(BIN)/http_server_zig $(SRC)

run: gcc
	$(BIN)/http_server 8080

run-zig: zig
	$(BIN)/http_server 8080

test: $(BIN)
	$(CC) $(CFLAGS) -o $(BIN)/test_arena tests/test_arena.c && $(BIN)/test_arena

clean:
	rm -rf $(BIN)
