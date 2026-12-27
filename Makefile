CXX      := clang++
CXXFLAGS := -std=c++20 -Wall -Wextra -g -isystem third_party
SANITIZE := -fsanitize=address,undefined

SOURCES      := $(wildcard src/*.cpp)
OBJECTS      := $(SOURCES:src/%.cpp=build/%.o)
TEST_OBJECTS := $(SOURCES:src/%.cpp=build/test/%.o)

.PHONY: all test clean

all: build/saferun

build/saferun: $(OBJECTS)
	$(CXX) $(CXXFLAGS) $^ -o $@

# The tests use a second build that stops at memory errors and undefined behaviour.
build/test/saferun: $(TEST_OBJECTS)
	$(CXX) $(CXXFLAGS) $(SANITIZE) $^ -o $@

# -MMD writes down which headers a file uses, so changing a header rebuilds the right files.
build/%.o: src/%.cpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -MMD -c $< -o $@

build/test/%.o: src/%.cpp
	@mkdir -p build/test
	$(CXX) $(CXXFLAGS) $(SANITIZE) -MMD -c $< -o $@

test: build/test/saferun
	SAFERUN=$(CURDIR)/build/test/saferun bash tests/phase1_test.sh

clean:
	rm -rf build

-include $(OBJECTS:.o=.d) $(TEST_OBJECTS:.o=.d)
