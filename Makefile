
MAJOR := 0
MINOR := 1
PATCH := 0
LABEL :=
VERSION ?= $(MAJOR).$(MINOR).$(PATCH)$(LABEL)
TOOLS_DEB ?= build/_deb/machine-asset-tools_riscv64.deb
TOOLS_TAR_NAME ?= build/_tar/machine-asset-tools
BOOST_VERSION ?= 1.90.0
BOOST_VERSION_U := $(subst .,_,$(BOOST_VERSION))
MACHINE_EMULATOR_VERSION ?= 0.20.0
MACHINE_GUEST_TOOLS_VERSION ?= 0.18.0
NLOHMANN_JSON_VERSION ?= 3.12.0
NLOHMANN_JSON_SHA ?= aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63

# The library requires GCC 14+ / Clang 19+ (see src/interprocess.hpp). Distributions where the
# default gcc is older usually ship a versioned gcc-14/g++-14, so prefer it when it is available.
GCC14 := $(shell command -v $(TOOLCHAIN_PREFIX)gcc-14 2>/dev/null)
GXX14 := $(shell command -v $(TOOLCHAIN_PREFIX)g++-14 2>/dev/null)

CC := $(if $(GCC14),$(TOOLCHAIN_PREFIX)gcc-14,$(TOOLCHAIN_PREFIX)gcc)
CXX := $(if $(GXX14),$(TOOLCHAIN_PREFIX)g++-14,$(TOOLCHAIN_PREFIX)g++)
AR := $(TOOLCHAIN_PREFIX)ar

# Downloader: hosts have either wget (builder image) or curl. Both take "<flag> <file> <url>".
DOWNLOAD := $(shell command -v wget >/dev/null 2>&1 && echo "wget -O" || echo "curl -fSL -o")

third_party_DIR := third-party
third_party_download_DIR := $(third_party_DIR)/downloads
boost_LIB       := $(third_party_DIR)/boost
guesttools_LIB  := $(third_party_DIR)/libcmt
cartesi_LIB     := $(third_party_DIR)/cartesi-machine
nlohmann_LIB    := $(third_party_DIR)/nlohmann

INCLUDE_FLAGS = -Iinclude -I$(third_party_DIR)

CFLAGS += -Wvla -O2 -g -Wall -Wextra \
       		-fno-strict-aliasing -fno-strict-overflow \
       		$(INCLUDE_FLAGS)
# C++ warning flags
WARN_CXXFLAGS = -Wall -Wextra -Wpedantic -Wformat \
			-Werror=format-security -Wno-missing-field-initializers

OPT_CXXFLAGS = -O2

# This fixes issues when running tests with QEMU,
# where interprocess attempts to call pthread_mutex_init(), which fails making interproces not work properly
DEFS += -DBOOST_INTERPROCESS_FORCE_GENERIC_EMULATION

# This fixes reproducibility issues with Boost.Unordered libraries across riscv64/x86_64/aarch64
DEFS += -DBOOST_UNORDERED_DISABLE_SSE2 -DBOOST_UNORDERED_DISABLE_NEON

CXXFLAGS += \
	-std=c++20 \
	$(INCLUDE_FLAGS) \
	$(WARN_CXXFLAGS) \
	$(OPT_CXXFLAGS)

# C++ flags to improve safety
HARDEN_CXXFLAGS = \
	-fhardened \
	-fno-strict-aliasing \
	-fno-strict-overflow

LIBCMA_CFLAGS += -Wstrict-aliasing=3 -fPIC

# Current architecture
ARCH := $(shell uname -m)

# Debian architecture name, used to pick the prebuilt cartesi-machine package (host builds only)
DEB_ARCH := $(if $(filter x86_64,$(ARCH)),amd64,$(if $(filter aarch64 arm64,$(ARCH)),arm64,))

# Fail early (and with an actionable message) when the toolchain is too old to build the library.
# Goals that don't compile anything are exempt, so `make clean`/`docker` still work anywhere.
NO_TOOLCHAIN_GOALS := clean distclean help docker docker-image docker-shell third-party \
	third-party-boost third-party-guest-tools \
	third-party-cartesi-machine third-party-nlohmann-json
CXX_VERSION_MAJOR := $(shell $(CXX) -dumpversion 2>/dev/null | cut -d. -f1)
CXX_MIN_VERSION := $(if $(findstring clang,$(shell $(CXX) --version 2>/dev/null | head -1)),19,14)
CXX_TOO_OLD := $(shell [ "$(CXX_VERSION_MAJOR)" -ge "$(CXX_MIN_VERSION)" ] 2>/dev/null || echo yes)

ifneq ($(filter-out $(NO_TOOLCHAIN_GOALS),$(or $(MAKECMDGOALS),all)),)
ifeq ($(CXX_TOO_OLD),yes)
$(error $(CXX) is version '$(CXX_VERSION_MAJOR)', but GCC 14+ / Clang 19+ is required. \
Install it (e.g. `apt install g++-14`) or point the build at one with `make CXX=<c++> CC=<cc>`)
endif
endif

DOCKERFILE ?= ubuntu.dockerfile
BUILDER_IMAGE ?= libcma-builder
SH ?= 'bash'

# The riscv64 image supplies the libcmt that the library links against, while its headers come from
# third-party/libcmt (via -Ithird-party). Both must be the same guest-tools release, so the image is
# built with the pin above rather than the dockerfile's own default. Alpine installs from the apk
# repository, which spells the version with an apk revision suffix.
# (kept on one line: a line continuation inside $(if ...) would inject a space into the value)
MACHINE_GUEST_TOOLS_APK_REVISION ?= r1
guesttools_APK_VERSION := $(MACHINE_GUEST_TOOLS_VERSION)-$(MACHINE_GUEST_TOOLS_APK_REVISION)
guesttools_IMAGE_VERSION := $(if $(filter alpine.dockerfile,$(DOCKERFILE)),$(guesttools_APK_VERSION),$(MACHINE_GUEST_TOOLS_VERSION))

ifneq ($(ARCH),riscv64)
all: docker
docker-image:
	docker build --platform linux/riscv64 \
		--build-arg MACHINE_GUEST_TOOLS_VERSION=$(guesttools_IMAGE_VERSION) \
		-f $(DOCKERFILE) -t $(BUILDER_IMAGE) --target builder .
docker: docker-image
	docker run --platform linux/riscv64 --rm -v $(PWD):/mnt/app -w /mnt/app -u $(shell id -u):$(shell id -g) $(BUILDER_IMAGE) make $(ARGS)
docker-shell: docker-image
	docker run --platform linux/riscv64 -it --rm -v $(PWD):/mnt/app -w /mnt/app -u $(shell id -u):$(shell id -g) $(BUILDER_IMAGE) $(SH) $(ARGS)
else
all: libcma
endif

#-------------------------------------------------------------------------------

ledger_SRC := \
	src/ledger_impl.cpp \
	src/ledger.cpp \
	src/utils.cpp

parser_SRC := \
	src/parser.cpp \
	src/parser_impl.cpp \

# Objects are kept per architecture: the riscv64 container build and a native host build share the
# same (bind-mounted) tree and must not clobber each other.
libcma_OBJDIR    := build/$(ARCH)
libcma_OBJ       := $(patsubst %.cpp,$(libcma_OBJDIR)/%.o,$(ledger_SRC) $(parser_SRC))
libcma_LIB       := $(libcma_OBJDIR)/libcma.a
libcma_SO        := $(libcma_OBJDIR)/libcma.so

#-------------------------------------------------------------------------------
# libcmt.
#
# On the host it is built from the vendored machine-guest-tools sources with the mock io backend
# (the same choice upstream's "mock" target makes), so no guest-tools installation is needed to
# build and run the library and its tests.
#
# On riscv64 the real io backend is used instead, and that one needs the cartesi Linux kernel
# headers (<linux/cartesi/cmio.h>), which only exist inside the guest environment — there libcmt
# comes from the machine-guest-tools package installed in the image, as it always has.

ifeq ($(ARCH),riscv64)

libcmt_LIB       :=
libcmt_LDFLAGS   := -lcmt

libcmt:
	@echo "libcmt comes from the machine-guest-tools package on riscv64 (its io backend needs the"
	@echo "cartesi Linux kernel headers); only host builds compile it from third-party/libcmt."

else

libcmt_SRC       := $(patsubst %,$(guesttools_LIB)/src/%,buf.c abi.c keccak.c merkle.c rollup.c util.c io-mock.c)
libcmt_OBJ       := $(patsubst $(guesttools_LIB)/src/%.c,$(libcma_OBJDIR)/libcmt/%.o,$(libcmt_SRC))
# Named libcmt.a inside libcma_OBJDIR so that plain "-L$(libcma_OBJDIR) -lcmt" resolves to it
# (that is what the sample apps already get through EXTRA_FLAGS).
libcmt_LIB       := $(libcma_OBJDIR)/libcmt.a
libcmt_LDFLAGS   := -L$(libcma_OBJDIR) -lcmt
LIBCMT_CFLAGS    := -ftrivial-auto-var-init=zero -Wstrict-aliasing=3 -fPIC

$(libcmt_SRC): $(guesttools_LIB)

$(libcmt_OBJ): $(libcma_OBJDIR)/libcmt/%.o: $(guesttools_LIB)/src/%.c
	mkdir -p $(@D)
	$(CC) $(CFLAGS) $(LIBCMT_CFLAGS) -MT $@ -MMD -MP -MF $(@:.o=.d) -c -o $@ $<

$(libcmt_LIB): $(libcmt_OBJ)
	$(AR) rcs $@ $^

libcmt: $(libcmt_LIB)

endif

#-------------------------------------------------------------------------------

$(libcma_OBJ): $(libcma_OBJDIR)/%.o: %.cpp
	mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(HARDEN_CXXFLAGS) $(LIBCMA_CFLAGS) $(DEFS) -MT $@ -MMD -MP -MF $(@:.o=.d) -c -o $@  $<

$(libcma_LIB): $(libcma_OBJ)
	$(AR) rcs $@ $^

$(libcma_SO): $(libcma_OBJ) $(libcmt_LIB)
	$(CXX) -shared -o $@ $(libcma_OBJ) $(libcmt_LDFLAGS)

libcma: $(libcma_LIB) $(libcma_SO)

#-------------------------------------------------------------------------------

# cartesi-machine (libcartesi + its C API headers) is only needed by the host-side
# account-driver-reader tool, and is only published for amd64/arm64.
third_party_LIBS := $(boost_LIB) $(guesttools_LIB) \
	$(nlohmann_LIB) $(if $(DEB_ARCH),$(cartesi_LIB),)

third-party: $(third_party_LIBS)

# The directories are order-only prerequisites: a plain prerequisite would re-extract every
# component on every build (the phony "third_party_DIR" always runs, and the directories' own
# timestamps change whenever any component is extracted).
# Note: this target cannot be named after $(third_party_DIR) itself -- that is the name of the
# "third-party" phony target, and depending on it would be circular.
third_party_DIR:
	mkdir -p $(third_party_DIR)

$(third_party_download_DIR):
	mkdir -p $(third_party_download_DIR)

third-party-boost: $(boost_LIB)
$(boost_LIB): $(third_party_download_DIR)/boost_$(BOOST_VERSION_U).tar.gz | third_party_DIR
	tar zxvf $(third_party_download_DIR)/boost_$(BOOST_VERSION_U).tar.gz --strip-components 1 -C $(third_party_DIR) boost_$(BOOST_VERSION_U)/boost

$(third_party_download_DIR)/boost_$(BOOST_VERSION_U).tar.gz: | $(third_party_download_DIR)
	$(DOWNLOAD) $@ https://archives.boost.io/release/$(BOOST_VERSION)/source/boost_$(BOOST_VERSION_U).tar.gz

# Headers land flat in $(guesttools_LIB) (so that -I$(third_party_DIR) resolves <libcmt/abi.h>),
# the sources under $(guesttools_LIB)/src — hence the two extractions with different strip depths.
guesttools_tar_HEADERS := abi.h buf.h rollup.h io.h ioctl.h merkle.h keccak.h util.h
guesttools_tar_SRC  := abi.c buf.c rollup.c io.c io-mock.c merkle.c keccak.c util.c
guesttools_SRCPATH 	:= machine-guest-tools-$(MACHINE_GUEST_TOOLS_VERSION)/sys-utils/libcmt
guesttools_HEADER_FILES := $(patsubst %,$(guesttools_SRCPATH)/include/libcmt/%,$(guesttools_tar_HEADERS))
guesttools_SRC_FILES    := $(patsubst %,$(guesttools_SRCPATH)/src/%,$(guesttools_tar_SRC))

third-party-guest-tools: $(guesttools_LIB)
$(guesttools_LIB): $(third_party_download_DIR)/machine-guest-tools_$(MACHINE_GUEST_TOOLS_VERSION).tar.gz | third_party_DIR
	mkdir -p $(guesttools_LIB)
	tar zxvf $(third_party_download_DIR)/machine-guest-tools_$(MACHINE_GUEST_TOOLS_VERSION).tar.gz --strip-components 5 -C $(guesttools_LIB) $(guesttools_HEADER_FILES)
	tar zxvf $(third_party_download_DIR)/machine-guest-tools_$(MACHINE_GUEST_TOOLS_VERSION).tar.gz --strip-components 3 -C $(guesttools_LIB) $(guesttools_SRC_FILES)

$(third_party_download_DIR)/machine-guest-tools_$(MACHINE_GUEST_TOOLS_VERSION).tar.gz: | $(third_party_download_DIR)
	$(DOWNLOAD) $@ https://github.com/cartesi/machine-guest-tools/archive/refs/tags/v$(MACHINE_GUEST_TOOLS_VERSION).tar.gz

#-------------------------------------------------------------------------------
# nlohmann/json, used by the parser. Vendored so that no system-wide header is needed.

third-party-nlohmann-json: $(nlohmann_LIB)
$(nlohmann_LIB): | third_party_DIR
	mkdir -p $(nlohmann_LIB)
	$(DOWNLOAD) $(nlohmann_LIB)/json.hpp https://github.com/nlohmann/json/releases/download/v$(NLOHMANN_JSON_VERSION)/json.hpp
	echo "$(NLOHMANN_JSON_SHA)  $(nlohmann_LIB)/json.hpp" | sha256sum -c --quiet

#-------------------------------------------------------------------------------
# cartesi-machine: the C API headers and the static libcartesi, taken from the prebuilt release
# package so that no system-wide emulator installation is needed. Only account-driver-reader (a
# host-side tool) links against it, and packages exist for amd64/arm64 only.

cartesi_INC_DIR := $(cartesi_LIB)/include
cartesi_LIB_DIR := $(cartesi_LIB)/lib
cartesi_DEB     := $(third_party_download_DIR)/machine-emulator_$(DEB_ARCH).deb

third-party-cartesi-machine: $(cartesi_LIB)
$(cartesi_LIB): $(cartesi_DEB) | third_party_DIR
	mkdir -p $(cartesi_INC_DIR) $(cartesi_LIB_DIR)
	ar p $(cartesi_DEB) data.tar.xz | tar Jx --strip-components 3 -C $(cartesi_INC_DIR) --wildcards './usr/include/cartesi-machine'
	ar p $(cartesi_DEB) data.tar.xz | tar Jx --strip-components 3 -C $(cartesi_LIB_DIR) './usr/lib/libcartesi.a'

$(cartesi_DEB): | $(third_party_download_DIR)
	@test -n "$(DEB_ARCH)" || { echo "no prebuilt cartesi-machine package for $(ARCH)"; exit 1; }
	$(DOWNLOAD) $@ https://github.com/cartesi/machine-emulator/releases/download/v$(MACHINE_EMULATOR_VERSION)/machine-emulator_$(DEB_ARCH).deb

#-------------------------------------------------------------------------------

# CXXFLAGS = -MMD --std=c++23 -O2 -Wall -pedantic $(INC)
# CFLAGS = -MMD -O2 -Wall -pedantic $(INC)

tools_OBJDIR    := build/$(ARCH)/tools
tools_SRC := \
	tools/account-driver-reader.cpp

# tools/merkle holds the hash-tree code the tool needs to prove drive contents without a machine.
# It is derived from the emulator's own Merkle sources, and hashes through libcartesi
# (cm_get_hash/cm_get_concat_hash), so it needs the cartesi-machine headers as well.
merkle_DIR := tools/merkle
TOOLS_INC = -I$(merkle_DIR)

MERKLE_SRC := $(patsubst %,$(merkle_DIR)/%,complete-merkle-tree.cpp pristine-merkle-tree.cpp)
MERKLE_OBJ := $(patsubst %.cpp,$(tools_OBJDIR)/%.o,$(MERKLE_SRC))

$(MERKLE_OBJ): $(tools_OBJDIR)/%.o: %.cpp $(cartesi_LIB)
	mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(CARTESI_INC) $(TOOLS_INC) -MT $@ -MMD -MP -MF $(@:.o=.d) -c -o $@  $<

tools_OBJDIR    := build/$(ARCH)/tools
tools_OBJ        := $(patsubst %.cpp,$(tools_OBJDIR)/%.o,$(tools_SRC))

$(tools_OBJ): $(tools_OBJDIR)/%.o: %.cpp
	mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(TOOLS_INC) $(HARDEN_CXXFLAGS) $(LIBCMA_CFLAGS) $(DEFS) -MT $@ -MMD -MP -MF $(@:.o=.d) -c -o $@  $<

ADREADER_OBJ = $(tools_OBJDIR)/account-driver-reader.o
SRC_INC = -Isrc

ledger_OBJ       := $(patsubst %.cpp,$(libcma_OBJDIR)/%.o,$(ledger_SRC))

# account-driver-reader is a host-side tool: it loads machine snapshots through libcartesi, which
# is only published for amd64/arm64. The vendored headers come first in the include path so that a
# system-wide (possibly stale) cartesi-machine installation can never be picked up instead.
CARTESI_INC = -I$(cartesi_INC_DIR)
# libcartesi.a is linked statically; slirp and OpenMP are its own undefined symbols. libslirp
# usually ships without the .so development symlink, hence the -l:libslirp.so.0 form.
CARTESI_LIBS = -L$(cartesi_LIB_DIR) -lcartesi -fopenmp -l:libslirp.so.0 -lm -lpthread

$(ADREADER_OBJ): $(tools_OBJDIR)/%.o: tools/%.cpp $(cartesi_LIB)
	mkdir -p $(@D)
	$(CXX) -std=c++23 $(CARTESI_INC) $(INCLUDE_FLAGS) $(WARN_CXXFLAGS) $(OPT_CXXFLAGS) $(TOOLS_INC) $(SRC_INC) $(HARDEN_CXXFLAGS) $(LIBCMA_CFLAGS) $(DEFS) -MT $@ -MMD -MP -MF $(@:.o=.d) -c -o $@  $<

ifeq ($(DEB_ARCH),)
account-driver-reader:
	@echo "account-driver-reader is a host-side tool: no libcartesi is published for $(ARCH)"; exit 1
else
account-driver-reader: $(ADREADER_OBJ) $(MERKLE_OBJ) $(ledger_OBJ)
	$(CXX) -o $(tools_OBJDIR)/$@ $^ $(CARTESI_LIBS)
endif


#-------------------------------------------------------------------------------

PREFIX ?= /usr
DESTDIR ?= .

install-run: $(libcma_SO)
	@mkdir -p $(DESTDIR)$(PREFIX)/lib
	@cp -f $(libcma_SO) $(DESTDIR)$(PREFIX)/lib

install-dev: $(libcma_LIB) build/ffi.h
	@mkdir -p $(DESTDIR)$(PREFIX)/lib
	@cp -f $(libcma_LIB) $(DESTDIR)$(PREFIX)/lib
	@mkdir -p $(DESTDIR)$(PREFIX)/include/libcma/
	@cp -f include/libcma/*.h $(DESTDIR)$(PREFIX)/include/libcma/
	@cp -f build/ffi.h $(DESTDIR)$(PREFIX)/include/libcma/
	@mkdir -p $(DESTDIR)$(PREFIX)/lib/pkgconfig
	@sed -e 's|@PREFIX@|$(PREFIX)|g' -e 's|@ARG_VERSION@|$(VERSION)|g'\
	    tools/libcma.pc.in > $(DESTDIR)$(PREFIX)/lib/pkgconfig/libcma.pc

install: install-run install-dev

tar-files-dev: PREFIX = /usr
tar-files-dev: DESTDIR = ./build/_install
tar-files-dev: install-dev
	mkdir -p $(shell dirname ${TOOLS_TAR_NAME})
	tar -czf ${TOOLS_TAR_NAME}-dev.tar.gz -C $(DESTDIR) .

tar-files-run: PREFIX = /usr
tar-files-run: DESTDIR = ./build/_install
tar-files-run: install-run
	mkdir -p $(shell dirname ${TOOLS_TAR_NAME})
	tar -czf ${TOOLS_TAR_NAME}.tar.gz -C $(DESTDIR) .

tar-files: PREFIX = /usr
tar-files: DESTDIR = ./build/_install
tar-files: tar-files-run tar-files-dev

control: build/control

build/control: tools/control.in
	@sed 's|ARG_VERSION|$(VERSION)|g' tools/control.in > build/control

deb: PREFIX = /usr
deb: DESTDIR = ./build/_install
deb: control install
	mkdir -p $(DESTDIR)/DEBIAN
	mkdir -p $(shell dirname ${TOOLS_DEB})
	cp build/control copyright $(DESTDIR)/DEBIAN/
	dpkg-deb -Zxz --root-owner-group --build $(DESTDIR) ${TOOLS_DEB}

#-------------------------------------------------------------------------------

test_OBJDIR := build/$(ARCH)/test
unittests_BINS := \
	$(test_OBJDIR)/ledger \
	$(test_OBJDIR)/file-ledger \
	$(test_OBJDIR)/buffer-ledger \
	$(test_OBJDIR)/single-ledger \
	$(test_OBJDIR)/parser

$(test_OBJDIR)/%: tests/%.c $(libcma_LIB)
	mkdir -p $(test_OBJDIR)
	$(CC) $(CFLAGS) -o $@ $^ -lm -lstdc++

$(test_OBJDIR)/parser: tests/parser.c $(libcma_LIB) $(libcmt_LIB)
	mkdir -p $(test_OBJDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(libcmt_LDFLAGS) -lstdc++

# Note: To compile and use shared libcma.so use:
# $(CC) $(CFLAGS) -o $@ $^ -lstdc++ -L$(libcma_OBJDIR) -lcma
# LD_LIBRARY_PATH=$(libcma_OBJDIR) ./$<

test: $(unittests_BINS)
	@echo "Running all tests..."
	for bin in $(unittests_BINS); do \
		echo "Running $$bin..."; \
		./$$bin || exit 1; \
	done

test-%: $(test_OBJDIR)/%
	./$<

#-------------------------------------------------------------------------------
SAMPLE=wallet_app

sample: $(libcma_LIB)
	$(MAKE) -C sample_apps/$(SAMPLE) EXTRA_FLAGS="-I$(PWD)/include -L$(PWD)/$(libcma_OBJDIR)"

#-------------------------------------------------------------------------------

HDRS := $(patsubst %,include/libcma/%, types.h ledger.h parser.h)
build/ffi.h: $(HDRS)
	cat $^ | sed \
		-e 's/\/\*.*\*\///g' \
		-e '/\/\*/,/\*\//d' \
		-e '/#if\s/,/#endif/d' \
		-e '/#define/d' \
		-e '/#endif/d' \
		-e '/#ifndef/d' \
		-e '/#ifdef/d' \
		-e '/extern/d' \
		-e '/#pragma/d' \
		-e 's/__attribute__((__packed__))//g' \
		-e 's/CMA_LEDGER_API //g' \
		-e 's/CMA_PARSER_API //g' \
		-e '/#include/d' > $@

#-------------------------------------------------------------------------------
LINTER_IGNORE_SOURCES=
LINTER_IGNORE_HEADERS=
LINTER_SOURCES=$(filter-out $(LINTER_IGNORE_SOURCES),$(strip $(wildcard src/*.cpp) $(wildcard tests/*.c) $(wildcard sample_apps/**/*.cpp)))
LINTER_HEADERS=$(filter-out $(LINTER_IGNORE_HEADERS),$(strip $(wildcard src/*.h) $(wildcard include/libcma/*.h)))

CLANG_TIDY=clang-tidy
CLANG_TIDY_TARGETS=$(patsubst %.cpp,%.clang-tidy,$(LINTER_SOURCES))

CLANG_FORMAT=clang-format
CLANG_FORMAT_FILES:=$(wildcard src/*.cpp) $(wildcard src/*.h) $(wildcard tests/*.c) $(wildcard sample_apps/*.cpp) $(wildcard include/libcma/*.h)
CLANG_FORMAT_IGNORE_FILES:=
CLANG_FORMAT_FILES:=$(strip $(CLANG_FORMAT_FILES))
CLANG_FORMAT_FILES:=$(filter-out $(CLANG_FORMAT_IGNORE_FILES),$(strip $(CLANG_FORMAT_FILES)))

EMPTY:=
SPACE:=$(EMPTY) $(EMPTY)
CLANG_TIDY_HEADER_FILTER=$(CURDIR)/($(subst $(SPACE),|,$(LINTER_HEADERS)))

%.clang-tidy: %.cpp
	$(CLANG_TIDY) --header-filter='$(CLANG_TIDY_HEADER_FILTER)' $< -- $(CXXFLAGS) 2>/dev/null
	$(CXX) $(CXXFLAGS) $< -MM -MT $@ -MF $@.d > /dev/null 2>&1
	touch $@

clangd-config:
	echo "$(CXXFLAGS)" | sed -e $$'s/ \{1,\}/\\\n/g' | grep -v "MMD" > compile_flags.txt

format:
	$(CLANG_FORMAT) -i $(CLANG_FORMAT_FILES)

check-format:
	$(CLANG_FORMAT) -Werror --dry-run $(CLANG_FORMAT_FILES)

lint: $(CLANG_TIDY_TARGETS)

#-------------------------------------------------------------------------------

help:
	@echo "Targets: (default: '*')"
	@echo "* all          - Build libcma targets"
	@echo "  libcma       - Build the library; to run on the cartesi-machine."
	@echo "                 (requires GCC 14+/Clang 19+; all dependencies are vendored"
	@echo "                  into third-party by 'make third-party')"
	@echo "  libcmt       - Build libcmt from the vendored guest-tools sources"
	@echo "                 (mock io backend off riscv64, so the host can run the tests)."
	@echo "  account-driver-reader"
	@echo "               - Build the host-side drive inspection tool (amd64/arm64 only;"
	@echo "                 links the vendored static libcartesi, needs libslirp)."
	@echo "  test         - Build and run tests on top of the target library on the riscv system."
	@echo "  install      - Install the library and C headers; on the host system."
	@echo "                 Use DESTDIR and PREFIX to customize the installation."
	@echo "  clean        - remove the binaries and objects."
	@echo "  docker-image - create docker image to build, run, and test library."
	@echo "  docker       - run make in the docker image (set ARGS for additional options)."

clean:
	@rm -rf build
	@rm -rf src/*.clang-tidy src/*.d
	@rm -rf tests/*.clang-tidy tests/*.d

distclean: clean
	@rm -rf compile_flags.txt
	@rm -rf $(third_party_DIR)

OBJ := $(libcma_OBJ)

.PHONY: all clean libcma libcmt third-party third-party-cartesi-machine third_party_DIR \
	account-driver-reader install \
	install-run install-dev tar-files control deb \
	docker docker-image docker-shell \
	test test-% control sample \
	clangd-config format check-format lint
-include $(OBJ:%.o=%.d)
