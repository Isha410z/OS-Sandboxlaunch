CXX = g++
CXXFLAGS = -std=c++11 -Wall -Wextra -g -pthread

TESTS = tests/loop tests/memhog tests/forkbomb tests/filewriter

all: sandbox $(TESTS)

sandbox: src/main.cpp
	$(CXX) $(CXXFLAGS) -o sandbox src/main.cpp

tests/%: tests/%.cpp
	$(CXX) $(CXXFLAGS) -o $@ $<

clean:
	rm -f sandbox $(TESTS)
