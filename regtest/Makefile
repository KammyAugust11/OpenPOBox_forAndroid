# Regression harness build: links the engine sources directly.
# No Android SDK / NDK / Gradle involved.
ENGINE = ../app/src/main/cpp/engine
CC ?= cc
# -std=gnu99 + -Wno-error=...: the Palm-era engine sources rely on
# implicit function declarations (lookup.c, romakana_he.c). GCC 14
# (current ubuntu-latest runners) makes those hard errors by
# default; GCC <= 13 only warns. Downgrade exactly those classes
# back to warnings so the harness builds on both. (fix110: this
# was the real cause of the CI regression-harness exit code 2 in
# fix106-fix109 - make failing, not the harness binary.)
CFLAGS ?= -O2 -Wall -Wno-unused-function -std=gnu99 \
  -Wno-error=implicit-function-declaration -Wno-error=implicit-int \
  -Wno-error=int-conversion -Wno-error=incompatible-pointer-types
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
