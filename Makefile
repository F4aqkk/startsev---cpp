CXXFLAGS ?= -O2 -Wall -Wextra -Wpedantic

.PHONY: all clean
all: .build/startsev

.build/startsev: main.cpp Makefile
	mkdir -p .build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -pthread main.cpp $(LDFLAGS) $(LDLIBS) -o $@

clean:
	rm -f .build/startsev
