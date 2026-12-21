CXX = g++
CXXFLAGS = -std=c++11 -Wall -Wextra -g

all: sandbox tests/loop tests/memhog

sandbox: src/main.cpp
	$(CXX) $(CXXFLAGS) -o sandbox src/main.cpp

tests/loop: tests/loop.cpp
	$(CXX) $(CXXFLAGS) -o tests/loop tests/loop.cpp

tests/memhog: tests/memhog.cpp
	$(CXX) $(CXXFLAGS) -o tests/memhog tests/memhog.cpp

clean:
	rm -f sandbox tests/loop tests/memhog
