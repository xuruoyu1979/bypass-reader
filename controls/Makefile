CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra
CFLAGS += -I/usr/include/libusb-1.0
LDLIBS += -lusb-1.0

all: ../build/vusdd

../build/vusdd: vusdd.c card_ram.c card_usb.c card.h vusb_proto.h
	$(CC) $(CFLAGS) -o $@ vusdd.c card_ram.c card_usb.c $(LDLIBS)

clean:
	rm -f ../build/vusdd

.PHONY: all clean
