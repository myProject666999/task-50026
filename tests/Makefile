CXX ?= g++
CXXFLAGS ?= -O2 -std=c++20 -Wall -Wextra -I../include
LIBS = ../build/libfparse.a -pthread

all: diff_test grammar_test perf_test

diff_test: diff_test.cpp $(LIBS)
	$(CXX) $(CXXFLAGS) diff_test.cpp $(LIBS) -o $@

grammar_test: grammar_test.cpp $(LIBS)
	$(CXX) $(CXXFLAGS) grammar_test.cpp $(LIBS) -o $@

perf_test: perf_test.cpp $(LIBS)
	$(CXX) $(CXXFLAGS) perf_test.cpp $(LIBS) -o $@

clean:
	rm -f diff_test grammar_test perf_test

.PHONY: all clean
