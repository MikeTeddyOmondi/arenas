CC      = gcc
ZIG     = zig cc
CFLAGS  = -Wall -Wextra -pthread
BIN     = bin
SRC     = examples/http.c

.PHONY: all gcc zig both clean run run-zig test weather weather-zig run-weather weather-json weather-json-zig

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

weather: $(BIN)
	$(CC) $(CFLAGS) -o $(BIN)/weather examples/weather.c -lcurl

weather-zig: $(BIN)
	$(ZIG) $(CFLAGS) -o $(BIN)/weather examples/weather.c -lcurl

run-weather: weather
	$(BIN)/weather London

weather-json: $(BIN)
	$(CC) $(CFLAGS) -o $(BIN)/weather_json examples/weather_json.c -lcurl

weather-json-zig: $(BIN)
	$(ZIG) $(CFLAGS) -o $(BIN)/weather_json examples/weather_json.c -lcurl

test: $(BIN)
	$(CC) $(CFLAGS) -o $(BIN)/test_arena tests/test_arena.c && $(BIN)/test_arena

clean:
	rm -rf $(BIN)
