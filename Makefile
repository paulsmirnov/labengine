# Сборка LabEngine для macOS (clang) и Windows/MinGW (gcc).
# В Visual Studio можно по-прежнему пользоваться labengine-vs*.sln.
#
#   make            - релизная библиотека и тестовая программа в bin/
#   make DEBUG=1    - отладочная сборка (с assert), библиотека liblabengine-dbg.a
#   make run        - собрать и запустить тестовую программу
#   make bench      - собрать и запустить замер скорости (окно закроется само)
#   make clean      - удалить результаты сборки

CC      ?= cc
AR      ?= ar
CFLAGS  ?= -std=c99 -Wall -Wextra -pedantic

ifeq ($(OS),Windows_NT)
  PLATFORM_LIBS := -lgdi32 -luser32
  EXE := .exe
else
  UNAME_S := $(shell uname -s)
  ifeq ($(UNAME_S),Darwin)
    PLATFORM_LIBS := -framework Cocoa
  else
    $(error LabEngine supports only macOS and Windows)
  endif
  EXE :=
endif

ifeq ($(DEBUG),1)
  CFLAGS += -g -O0
  SUFFIX := -dbg
else
  CFLAGS += -O2 -DNDEBUG
  SUFFIX :=
endif

BIN := bin
OBJ := obj/make$(SUFFIX)
LIB := $(BIN)/liblabengine$(SUFFIX).a
TEST := $(BIN)/labtest$(SUFFIX)$(EXE)
BENCH := $(BIN)/labbench$(SUFFIX)$(EXE)

.PHONY: all run bench clean

all: $(LIB) $(TEST)

$(OBJ) $(BIN):
	mkdir -p $@

$(OBJ)/labengine.o: source/labengine.c source/labengine.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(LIB): $(OBJ)/labengine.o | $(BIN)
	rm -f $@
	$(AR) rcs $@ $^

$(TEST): test/labtest.c $(LIB) | $(BIN)
	$(CC) $(CFLAGS) $< -o $@ -L$(BIN) -llabengine$(SUFFIX) $(PLATFORM_LIBS) -lm

run: $(TEST)
	./$(TEST)

$(BENCH): test/labbench.c $(LIB) | $(BIN)
	$(CC) $(CFLAGS) $< -o $@ -L$(BIN) -llabengine$(SUFFIX) $(PLATFORM_LIBS) -lm

bench: $(BENCH)
	./$(BENCH)

clean:
	rm -rf $(OBJ) $(LIB) $(TEST) $(BENCH)
