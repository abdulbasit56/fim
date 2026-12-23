# Makefile for the File Integrity Monitor (CSC322 Project #26)

CC     = gcc
CFLAGS = -Wall -Wextra -std=gnu99 -pthread
TARGET = fim

all: $(TARGET)

$(TARGET): fim.c
	$(CC) $(CFLAGS) -o $(TARGET) fim.c

# Run the automated test suite (builds first if needed)
test: $(TARGET)
	bash tests/run_tests.sh

# Remove the binary and all generated runtime files
clean:
	rm -f $(TARGET) baseline.db fim.log
	rm -rf testdata/work

.PHONY: all test clean
