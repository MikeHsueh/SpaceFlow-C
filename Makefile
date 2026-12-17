CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Wpedantic -pthread
CPPFLAGS ?=
LDFLAGS ?=

STRESS_CLIENTS ?= 128
STRESS_ROUNDS ?= 10
SPACEFLOW_DATA ?= data

.PHONY: all init demo stress test clean

all: libspaceflow.so libbooking.so seat-server stress-client seed-db

libspaceflow.so: core/protocol.c core/protocol.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -fPIC -shared core/protocol.c $(LDFLAGS) -o $@

libbooking.so: core/booking.c core/booking.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -fPIC -shared core/booking.c $(LDFLAGS) -lsqlite3 -o $@

seat-server: core/server.c core/booking.h core/protocol.h libspaceflow.so libbooking.so
	$(CC) $(CPPFLAGS) $(CFLAGS) core/server.c $(LDFLAGS) -L. -Wl,-rpath,'$$ORIGIN' \
		-lspaceflow -lbooking -lsqlite3 -pthread -o $@

stress-client: core/demo.c core/protocol.h libspaceflow.so
	$(CC) $(CPPFLAGS) $(CFLAGS) core/demo.c $(LDFLAGS) -L. -Wl,-rpath,'$$ORIGIN' \
		-lspaceflow -pthread -lm -o $@

seed-db: core/seed.c
	$(CC) $(CPPFLAGS) $(CFLAGS) core/seed.c $(LDFLAGS) -lsqlite3 -o $@

init: seed-db
	SPACEFLOW_DATA=$(SPACEFLOW_DATA) ./seed-db

demo: all
	STRESS_CLIENTS=128 STRESS_ROUNDS=1 bash tests/stress.sh

stress: all
	STRESS_CLIENTS=$(STRESS_CLIENTS) STRESS_ROUNDS=$(STRESS_ROUNDS) bash tests/stress.sh

test: all
	STRESS_CLIENTS=128 STRESS_ROUNDS=10 bash tests/stress.sh

clean:
	rm -f seat-server stress-client seed-db libspaceflow.so libbooking.so
