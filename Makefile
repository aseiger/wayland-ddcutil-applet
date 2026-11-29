# bar_applet – wf-panel-pi plugin for Raspberry Pi OS (Wayland)
# Builds a shared library that wf-panel-pi loads at runtime.

PLUGIN_NAME = bar_applet

# Paths -------------------------------------------------------------------
PKG_CFG    = pkg-config
PLUGIN_DIR = $(shell $(PKG_CFG) --variable=plugindir wf-panel-pi)

# Toolchain ---------------------------------------------------------------
CXX     ?= g++
CC      ?= gcc

WFP_CFLAGS  := $(shell $(PKG_CFG) --cflags wf-panel-pi)
GTK_CFLAGS  := $(shell $(PKG_CFG) --cflags gtkmm-3.0)
GTK_LIBS    := $(shell $(PKG_CFG) --libs   gtkmm-3.0)

# In-process DDC/CI backend (optional but preferred): libddcutil.  When the
# shared library is absent we compile ddc.c as a stub (-DDDC_NO_LIB) and the
# applet keeps working through the `ddcutil` CLI fallback.
HAVE_DDCUTIL := $(shell ldconfig -p 2>/dev/null | grep -q 'libddcutil\.so' && echo yes)
ifeq ($(HAVE_DDCUTIL),yes)
LDFLAGS     += -lddcutil
else
CFLAGS      += -DDDC_NO_LIB
endif

COMMON_FLAGS = -Wall -Wextra -fPIC -O2 -pthread $(GTK_CFLAGS) $(WFP_CFLAGS)
CXXFLAGS    += $(COMMON_FLAGS) -std=c++17
CFLAGS      += -Wall -Wextra -fPIC -O2 -pthread
LDFLAGS     += -shared -pthread $(GTK_LIBS)

# Sources -----------------------------------------------------------------
CXX_SRC = src/bar_applet.cpp
C_SRC   = src/ddc.c src/brightness.c src/volume.c src/lcdstats.c \
          src/dimap.c src/dimctl_client.c
OBJS    = $(CXX_SRC:.cpp=.o) $(C_SRC:.c=.o)
TARGET  = lib$(PLUGIN_NAME).so

# Rules -------------------------------------------------------------------
# NOTE: `all` must stay the first target in this file — it is make's default
# goal.  (integration-test lives below for exactly that reason.)
.PHONY: all clean install uninstall integration-test ddc-selftest dimap-check contract-test selftest

all: $(TARGET)

# Integration tests (real C client <-> real Python displaycontrol server,
# on a private socket — safe alongside the live lcdstats service).
IPC_TEST_FILTER ?=
integration-test:
	python3 tests/test_ipc_integration.py $(IPC_TEST_FILTER)

# Brightness mapping sanity: monotonicity, endpoints, pos<->(DDC,overlay) round trip.
dimap-check:
	@mkdir -p build
	$(CC) -O2 -Wall -Wextra -o build/dimap_check tests/dimap_check.c src/dimap.c -lm
	@build/dimap_check

# Pin the dimctl socket protocol: command words must match on both sides, and
# hide must park (not exit) so re-entering the dim range costs ~12ms not ~250ms.
contract-test:
	@python3 tests/dimctl_contract.py

# Does the overlay really cover the screen?  Add --photometric to photograph it
# (dims the screen ~2s):  ./dimctl/selftest.sh --photometric
selftest:
	@./dimctl/selftest.sh

# Exercise the libddcutil backend against the real monitor (read VCP 0x10 /
# 0x62, write+verify brightness, restore).  Needs libddcutil at build time.
ddc-selftest:
ifeq ($(HAVE_DDCUTIL),yes)
	@mkdir -p build
	$(CC) $(CFLAGS) -Isrc tests/ddc_selftest.c src/ddc.c -o build/ddc_selftest -lddcutil
	build/ddc_selftest
else
	@echo "libddcutil not found (apt install libddcutil-dev) — selftest skipped"
endif

src/%.o: src/%.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<

src/%.o: src/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

$(TARGET): $(OBJS)
	$(CXX) -o $@ $^ $(LDFLAGS)

clean:
	rm -f $(TARGET) $(OBJS) build/integration_client build/ddc_selftest

install: $(TARGET)
	install -d $(DESTDIR)$(PLUGIN_DIR)
	install -m 0755 $(TARGET) $(DESTDIR)$(PLUGIN_DIR)/$(TARGET)
	@echo ""
	@echo "Installed to $(DESTDIR)$(PLUGIN_DIR)/$(TARGET)"
	@echo "Add 'bar_applet' to your panel config, then restart:"
	@echo "  killall wf-panel-pi; wf-panel-pi &"
	@home=$$HOME; [ -n "$$SUDO_USER" ] && [ -d "/home/$$SUDO_USER" ] && home=/home/$$SUDO_USER; \
	 if command -v dimctl >/dev/null 2>&1 || [ -x "$$home/.local/bin/dimctl" ]; then :; else \
	   echo ""; \
	   echo "WARNING: no 'dimctl' daemon found for $$home."; \
	   echo "         The brightness bar will stop at the panel's DDC floor (~25%)"; \
	   echo "         and dimming below it silently does nothing. It needs no sudo:"; \
	   echo ""; \
	   echo "           make -C dimctl install"; \
	 fi

uninstall:
	rm -f $(DESTDIR)$(PLUGIN_DIR)/$(TARGET)
	@echo "Uninstalled. Restart wf-panel-pi to take effect."
