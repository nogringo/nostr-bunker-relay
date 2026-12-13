BIN  ?= bunker-relay
APPS ?= relay
OPT  ?= -O3 -g

include golpe/rules.mk

# golpe doesn't regenerate these when the features in golpe.yaml change
build/golpe.h build/main.cpp: golpe.yaml

LDLIBS += -lsecp256k1
ifeq ($(shell uname -s),Darwin)
LDLIBS += -luv
BREW_PREFIX    := $(shell brew --prefix 2>/dev/null)
OPENSSL_PREFIX := $(shell brew --prefix openssl 2>/dev/null)
ifneq ($(BREW_PREFIX),)
BREW_INCS += -I$(BREW_PREFIX)/include
BREW_LIBS += -L$(BREW_PREFIX)/lib
endif
ifneq ($(OPENSSL_PREFIX),)
BREW_INCS += -I$(OPENSSL_PREFIX)/include
BREW_LIBS += -L$(OPENSSL_PREFIX)/lib
endif
INCS      += $(BREW_INCS)
LDFLAGS   += $(BREW_LIBS)
# Propagate to sub-makes (e.g. uWebSockets) that honor XCXXFLAGS / XLDFLAGS
export XCXXFLAGS += $(BREW_INCS)
export XLDFLAGS  += $(BREW_LIBS)
endif

build/StrfryTemplates.h: $(shell find src/tmpls/ -type f -name '*.tmpl')
	PERL5LIB=golpe/vendor/ perl golpe/external/templar/templar.pl src/tmpls/ strfrytmpl $@

src/apps/relay/RelayWebsocket.o: build/StrfryTemplates.h

.PHONY: test-unit
test-unit: build/subid_tests build/ratelimiter_tests
	build/subid_tests
	build/ratelimiter_tests

build/subid_tests: test/tests/SubIdTests.cpp build/golpe.h
	$(CXX) $(CXXFLAGS) $(INCS) $< -o $@

build/ratelimiter_tests: test/tests/RateLimiterTests.cpp src/apps/relay/RateLimiter.h build/golpe.h
	$(CXX) $(CXXFLAGS) $(INCS) $< -o $@
