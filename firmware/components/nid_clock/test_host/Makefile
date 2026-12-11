# Tests sur PC de nid_clock (correction de dérive, registres DS1307 / DS3231) : make (ou make test)
CC ?= gcc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror -D_DEFAULT_SOURCE

test: test_nid_clock_calc test_nid_clock_rtc_regs
	./test_nid_clock_calc
	./test_nid_clock_rtc_regs

test_nid_clock_calc: test_nid_clock_calc.c ../nid_clock_calc.h
	$(CC) $(CFLAGS) -I.. -o $@ test_nid_clock_calc.c

test_nid_clock_rtc_regs: test_nid_clock_rtc_regs.c ../nid_clock_rtc_regs.h
	$(CC) $(CFLAGS) -I.. -o $@ test_nid_clock_rtc_regs.c

clean:
	rm -f test_nid_clock_calc test_nid_clock_rtc_regs

.PHONY: test clean
