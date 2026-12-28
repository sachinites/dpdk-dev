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

.PHONY: all clean

all: $(LIB)

$(LIB): $(OBJ)
	$(AR) $(ARFLAGS) $@ $^

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -f $(OBJ) $(LIB)
