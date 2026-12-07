CROSS_COMPILE ?=
CC = $(CROSS_COMPILE)gcc
CFLAGS ?= -Wall -Wextra -Werror -g

.PHONY: all default clean

all: aesdsocket

default: all

aesdsocket: aesdsocket.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f aesdsocket
