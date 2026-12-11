CXX ?= g++
CXXFLAGS ?= -O3 -std=c++20 -Wall -Wextra -Wno-unused-parameter -Iinclude -Isrc \
            -fno-exceptions -fno-rtti -fvisibility=hidden -pthread
LDFLAGS ?= -pthread

GENERATED = src/fparse_powers.h
SRC = src/fparse.cpp
OBJ = build/fparse.o

all: build/libfparse.a build/libfparse.so

$(GENERATED): tools/gen_powers.py
	python3 tools/gen_powers.py

$(OBJ): $(SRC) $(GENERATED) | build
	$(CXX) $(CXXFLAGS) -c $(SRC) -o $@

build/libfparse.a: $(OBJ)
	ar rcs $@ $^

build/libfparse.so: $(SRC) $(GENERATED) | build
	$(CXX) $(CXXFLAGS) -fPIC -shared $(SRC) -o $@ $(LDFLAGS)

build:
	mkdir -p build

test: build/libfparse.a
	$(MAKE) -C tests

clean:
	rm -rf build $(GENERATED)
	$(MAKE) -C tests clean || true

.PHONY: all clean test
