CXX ?= g++
CXXFLAGS ?= -O2
WRILOG_FLAGS = -std=c++20 -Wall -Wextra -pthread

.PHONY: all run clean

all: logger_tests main

logger_tests: logger_tests.cpp logger.hpp
	$(CXX) $(WRILOG_FLAGS) $(CXXFLAGS) logger_tests.cpp -o logger_tests

main: main.cpp logger.hpp
	$(CXX) $(WRILOG_FLAGS) $(CXXFLAGS) main.cpp -o main

run: logger_tests
	./logger_tests

clean:
	rm -f logger_tests main
