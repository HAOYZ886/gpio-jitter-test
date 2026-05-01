CC := /path/to/toolchain/unknown-none-linux-gnu-gcc
CFLAGS := -O2 -g
INCLUDES := -I./

LIB := #-static

TARGET = app_jitter

OBJS = app_jitter.c

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $^ $(LIB) $(CFLAGS) $(INCLUDES) -o $@

clean:
	rm -rf $(TARGET) *.o

.PHONY: all clean
