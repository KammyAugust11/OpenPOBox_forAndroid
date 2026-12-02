# Regression harness build: links the engine sources directly.
# No Android SDK / NDK / Gradle involved.
ENGINE = ../app/src/main/cpp/engine
CC ?= cc
CFLAGS ?= -O2 -Wall -Wno-unused-function
# -DUNIX: romakana.h maps StrLen/StrCat only under UNIX, and
# romakana_he.c allocates its table only under UNIX (same define
# the desktop build uses; see ../app/src/main/cpp/CMakeLists.txt).
CPPFLAGS += -DPOBOX_NO_PARALLEL -DUNIX -I$(ENGINE)

SRCS = regtest_main.c \
       $(ENGINE)/poboxlib.c $(ENGINE)/asearch.c $(ENGINE)/lookup.c \
       $(ENGINE)/pbconv.c $(ENGINE)/pblex.c $(ENGINE)/romakana_he.c

regtest_bin: $(SRCS) $(ENGINE)/poboxlib.h $(ENGINE)/pbconv.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(SRCS) -lm

clean:
	rm -f regtest_bin

.PHONY: clean
