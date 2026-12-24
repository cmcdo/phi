# Phi. `make` builds ./phi; `make check` runs the unit tests under
# AddressSanitizer and UndefinedBehaviorSanitizer; `make build/bench_chat`
# builds the chat memory benchmark.
#
# Each source file compiles to its own object, in parallel, and only again
# when it or a header it includes changes (the .d files gcc writes say
# which). Phi's /restart runs `make` here before it restarts.

CC = gcc
WARNINGS = -Wall -Wextra -Wshadow -Wswitch-enum -Wvla -Wformat=2 -Werror
CFLAGS = -std=c23 -D_GNU_SOURCE -O2 -g $(WARNINGS)
SANITIZE = -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
LDLIBS = -lssl -lcrypto -lm
MAKEFLAGS += -j$(shell nproc) --no-print-directory

UI_SOURCES = src/composer.c src/shell.c src/ui_state.c src/ui_draw.c
SOURCES = src/util.c src/json.c src/tls.c src/http.c src/sse.c src/auth.c src/chat.c src/video.c src/jobs.c src/patch.c src/tools.c src/extensions.c src/events.c src/codex.c src/agent.c src/term.c src/keys.c src/rc.c src/bindings.c src/screen.c src/editor.c src/theme.c src/transcript.c src/motion.c src/inscription.c src/models.c src/complete.c src/runner.c src/board.c src/clipboard.c $(UI_SOURCES) src/ui.c
TEST_SOURCES = src/clipboard.c src/board.c src/util.c src/json.c src/http.c src/sse.c src/tls.c src/chat.c src/video.c src/jobs.c src/patch.c src/tools.c src/extensions.c src/events.c src/keys.c src/rc.c src/bindings.c src/screen.c src/editor.c src/theme.c src/transcript.c src/motion.c src/inscription.c src/auth.c src/models.c src/complete.c src/runner.c src/agent.c src/codex.c $(UI_SOURCES)
BENCH_SOURCES = src/util.c src/json.c src/tls.c src/http.c src/chat.c src/jobs.c src/video.c

# Phi's objects, and the tests' (built with the sanitizers), kept apart.
OBJECTS = $(patsubst src/%.c,build/obj/%.o,$(SOURCES) src/main.c)
UNIT_SOURCES = tests/unit.c $(sort $(wildcard tests/unit/*.c))
UNIT_OBJECTS = $(patsubst tests/%.c,build/test/%.o,$(UNIT_SOURCES))
TEST_OBJECTS = $(patsubst src/%.c,build/test/%.o,$(TEST_SOURCES)) $(UNIT_OBJECTS)
BENCH_OBJECTS = $(patsubst src/%.c,build/obj/%.o,$(BENCH_SOURCES)) build/obj/bench_chat.o

# One descriptor per folder. Include all filenames in the generated list:
# removing even a helper .c must relink both binaries, without make clean.
# Only read literal C identifiers. Never include or evaluate user configuration.
DISABLED := $(shell dir="$${XDG_CONFIG_HOME:-}"; \
  if [ "$${dir#/}" = "$$dir" ]; then dir="$$HOME/.config"; fi; \
  rc="$$dir/phi2/phi.config"; if test -e "$$rc"; then \
  awk '{sub(/\r$$/, "")} NF == 2 && $$1 == "disable" && $$2 ~ /^[A-Za-z_][A-Za-z_0-9]*$$/ {print $$2}' "$$rc"; fi)
ifneq ($(.SHELLSTATUS),0)
$(error Could not read phi.config)
endif
EXT_SRC := $(filter-out $(addprefix extensions/,$(addsuffix /%,$(DISABLED))),$(sort $(wildcard extensions/*/*.c)))
EXT_NAMES := $(sort $(patsubst extensions/%/,%,$(dir $(EXT_SRC))))
OBJECTS += $(patsubst %.c,build/obj/%.o,$(EXT_SRC))
TEST_OBJECTS += $(patsubst %.c,build/test/%.o,$(EXT_SRC))

SOOT_DIR ?= $(HOME)/soot
SOOT_CORE ?= $(wildcard $(SOOT_DIR)/build/libsoot-core.a)

phi: $(OBJECTS) $(SOOT_CORE)
	@set -e; tmp=build/phi.$$$$; trap 'rm -f "$$tmp"' EXIT; \
	  $(CC) $(CFLAGS) $(OBJECTS) $(SOOT_CORE) -o $$tmp $(LDLIBS); mv -f $$tmp $@

.PHONY: FORCE
build/soot.config: FORCE | build/obj
	@set -e; tmp=$@.$$$$; echo '$(SOOT_DIR) $(SOOT_CORE)' > $$tmp; \
	  if cmp -s $$tmp $@; then rm $$tmp; else mv $$tmp $@; fi

build/obj/shell.o: build/soot.config
ifneq ($(SOOT_CORE),)
build/obj/shell.o: private CFLAGS += -DPHI_SOOT -I$(SOOT_DIR)/src
endif

build/extensions.inc: FORCE | build/obj
	@set -e; tmp=$@.$$$$; { \
	  echo '// $(EXT_SRC)'; \
	  for name in $(EXT_NAMES); do echo "extern const Extension extension_$$name;"; done; \
	  echo 'static const char *const extension_names[] = {'; \
	  for name in $(EXT_NAMES); do echo "    \"$$name\","; done; \
	  echo '    nullptr };'; \
	  echo 'static const Extension *const extensions[] = {'; \
	  for name in $(EXT_NAMES); do echo "    &extension_$$name,"; done; \
	  echo '    nullptr };'; \
	} > $$tmp; if cmp -s $$tmp $@; then rm $$tmp; else mv $$tmp $@; fi

# Only video attachments need Python. Embed the decoder for detached runners.
build/video.inc: src/video.py | build/obj
	@sed 's/\\/\\\\/g; s/"/\\"/g; s/^/"/; s/$$/\\n"/' $< > $@.tmp && mv $@.tmp $@

build/obj/video.o build/test/video.o: build/video.inc

build/obj/extensions.o build/test/extensions.o: build/extensions.inc

build/obj/extensions/%.o: extensions/%.c build/extensions.inc
	mkdir -p $(@D)
	$(CC) $(CFLAGS) -Isrc -MMD -MP -c $< -o $@

build/test/extensions/%.o: extensions/%.c build/extensions.inc
	mkdir -p $(@D)
	$(CC) $(CFLAGS) -O1 $(SANITIZE) -Isrc -MMD -MP -c $< -o $@

build/obj/%.o: src/%.c | build/obj
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

build/obj/bench_chat.o: tests/bench_chat.c | build/obj
	$(CC) $(CFLAGS) -Isrc -MMD -MP -c $< -o $@

build/test/%.o: src/%.c | build/test
	$(CC) $(CFLAGS) -O1 $(SANITIZE) -MMD -MP -c $< -o $@

$(UNIT_OBJECTS): build/test/%.o: tests/%.c | build/test
	mkdir -p $(@D)
	$(CC) $(CFLAGS) -O1 $(SANITIZE) -Isrc -MMD -MP -c $< -o $@

build/obj build/test:
	mkdir -p $@

build/unit: $(TEST_OBJECTS)
	$(CC) $(CFLAGS) -O1 $(SANITIZE) $(TEST_OBJECTS) -o $@ $(LDLIBS)

check: build/unit
	./build/unit
	rm -rf build/unit-*
	sh tests/extensions.sh

# Memory with a chat loaded; see tests/bench_chat.c.
build/bench_chat: $(BENCH_OBJECTS)
	$(CC) $(CFLAGS) $(BENCH_OBJECTS) -o $@ $(LDLIBS)

# Offline developer tool. Keep all font and PNG dependencies out of Phi.
# Share state and drawing with Phi, but not its entry point or terminal loop.
PREVIEW_OBJECTS = $(filter-out build/obj/main.o build/obj/ui.o,$(OBJECTS)) build/obj/preview.o
.PHONY: preview check-preview
preview: phi build/preview

build/obj/preview.o: tests/preview.c | build/obj
	@pkg-config --exists pangocairo || { echo 'make preview needs pkg-config and pangocairo development files' >&2; exit 1; }
	$(CC) $(CFLAGS) -Isrc $$(pkg-config --cflags pangocairo) -MMD -MP -c $< -o $@

build/preview: $(PREVIEW_OBJECTS) $(SOOT_CORE)
	$(CC) $(CFLAGS) $(PREVIEW_OBJECTS) $(SOOT_CORE) -o $@ $(LDLIBS) $$(pkg-config --libs pangocairo) -Wl,--wrap=monotonic_ms,--wrap=wall_time_s

check-preview: preview
	sh tests/preview.sh $(EXT_NAMES)

clean:
	rm -rf phi build

.PHONY: check clean

-include $(OBJECTS:.o=.d) $(TEST_OBJECTS:.o=.d) $(BENCH_OBJECTS:.o=.d) build/obj/preview.d
