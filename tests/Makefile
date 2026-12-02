# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors
#
# usage: make -f tests/Makefile check   builds the host tests with the host's cc
#   and runs them from the repository's top directory; make -f tests/Makefile clean

HOSTCC ?= cc
O      ?= tests/build
CFLAGS := -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -I. \
	-fsanitize=address,undefined -fno-sanitize-recover=all

check: $(O)/test
	$(O)/test tests/fixtures

$(O)/test: tests/test.c plist.c plist.h jobspec.c jobspec.h relay.c relay.h logins.c logins.h fetch.c fetch.h
	mkdir -p $(O)
	$(HOSTCC) $(CFLAGS) tests/test.c plist.c jobspec.c relay.c logins.c fetch.c -o $@

clean:
	rm -rf $(O)

.PHONY: check clean
