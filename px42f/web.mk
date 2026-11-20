# The simulator in a web page: `make web` builds build/web (index.html,
# overlay.png, $(NAME).js, $(NAME).wasm, $(NAME).data), the app compiled to WebAssembly
# and running in the browser, what it saves kept there. Needs Emscripten
# (brew install emscripten).
#
# Include it from the Makefile after NAME, KIND, SRC and HEADERS
# (include px42f/web.mk), or give it to make with the Makefile:
#     make -f Makefile -f px42f/web.mk web
# WEB_TITLE (the page's title; NAME if not set) and WEB_LINKS (HTML after
# "The PX-42F app, running in your browser.") can come from the command line.
#
# The drive the app starts with is sim/drive and the calculator's tones
# (sim/web_sounds); a visitor's own files are kept, only missing ones added.

WEB_TITLE ?= $(NAME)
WEB_LINKS ?=
# What's packed, for make to know when to pack it again: the folders, and
# the files whose names make can take (not "Samsung TV.ir").
WEB_FILES := $(shell find sim/drive sim/web_sounds \( -type d -o -type f ! -name '* *' ! -name .DS_Store \) 2>/dev/null)

.PHONY: web
web: build/web/index.html

build/web/index.html: $(SRC) $(HEADERS) $(wildcard sim/*.c sim/*.h sim/fonts/*) sim/web.html sim/web_pre.js sim/overlay.png \
                      px42f/web.mk $(WEB_FILES)
	rm -rf build/web
	mkdir -p build/web
	emcc -O2 -std=gnu11 -Ipx42f -Isrc -Isim -DSIM_APP_DIR='"/BIN/$(KIND)/$(NAME)"' \
	   $(SRC) sim/*.c sim/fonts/*.c -sASYNCIFY -sEXIT_RUNTIME=1 -sALLOW_MEMORY_GROWTH=1 \
	   -lidbfs.js --pre-js sim/web_pre.js --exclude-file '*.DS_Store' \
	   $(if $(wildcard sim/drive),--preload-file sim/drive@/start) \
	   --preload-file sim/web_sounds@/start/SOUNDS \
	   -o build/web/$(NAME).js
	sed -e 's|{{TITLE}}|$(WEB_TITLE)|g' -e 's|{{NAME}}|$(NAME)|g' -e 's|{{LINKS}}|$(WEB_LINKS)|g' \
	   sim/web.html > $@
	cp sim/overlay.png build/web/overlay.png
