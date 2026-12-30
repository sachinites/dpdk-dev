LIB     := libdp.a
SRC     := dp_ctx.cpp \
           dp_cli_tree.cpp \
           dp-program/dp_prog_api.cpp \
           Interface/dp_intf_store.cpp \
           Interface/dp_intf_cli.cpp \
           Interface/dp_intf_recv_xmit.cpp \

OBJ     := $(SRC:.cpp=.o)

CXX     := g++
PKG_CONFIG  ?= pkg-config
DPDK_CFLAGS := $(shell $(PKG_CONFIG) --cflags libdpdk)

CXXFLAGS := -g -O2 -Wall -Wextra -I. -I../libs $(DPDK_CFLAGS)

AR      := ar
ARFLAGS := rcs

DPDK_LIBS   := $(shell $(PKG_CONFIG) --libs libdpdk)
TEST    := Interface/dp_core_alloc_test.exe

.PHONY: all clean test

all: $(LIB)

$(LIB): $(OBJ)
	$(AR) $(ARFLAGS) $@ $^

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

# Core allocation tests : no NIC, hugepages or root needed
$(TEST): Interface/dp_core_alloc_test.cpp Interface/dp_intf_recv_xmit.cpp
	$(CXX) $(CXXFLAGS) $< -o $@ $(DPDK_LIBS) -lncurses

test: $(TEST)
	./$(TEST)

clean:
	rm -f $(OBJ) $(LIB) $(TEST)
