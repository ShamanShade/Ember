# Builds the Ember Server PKG with the OpenOrbis PS4 toolchain (OO_PS4_TOOLCHAIN must point at it).
# GitHub builds it for you: .github/workflows/build-ps4.yml. By hand, on Linux:
#   make deps && make
# deps/ holds cJSON and the SQLite amalgamation. sce_sys/about/right.sprx and sce_module/*.prx are
# built from the toolchain's src/modules (build-and-copy.sh); the app won't start without libc.prx.

TITLE       := Ember Server
VERSION     := 1.00
TITLE_ID    := EMBR00001
CONTENT_ID  := IV0000-EMBR00001_00-EMBERSERVER00000

TOOLCHAIN   := $(OO_PS4_TOOLCHAIN)
PKGTOOL     := $(TOOLCHAIN)/bin/linux/PkgTool.Core
CC          := clang
LD          := ld.lld
OBJDIR      := build
CFLAGS      := --target=x86_64-pc-freebsd12-elf -fPIC -funwind-tables -O2 -c -isysroot $(TOOLCHAIN) \
               -isystem $(TOOLCHAIN)/include -Ideps -DEMBER_PS4
# no threads, no extensions, no memory-mapped I/O: the plainest SQLite there is. MINIMUM_FILE_DESCRIPTOR=0:
# PS4 apps start without stdin/stdout/stderr, and SQLite otherwise refuses fds 0-2 and needs /dev/null
SQLITE      := -DSQLITE_THREADSAFE=0 -DSQLITE_MINIMUM_FILE_DESCRIPTOR=0 -DSQLITE_OMIT_WAL -DSQLITE_TEMP_STORE=3 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_MAX_MMAP_SIZE=0 \
               -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_OMIT_SHARED_CACHE -DHAVE_USLEEP=1
LDFLAGS     := -m elf_x86_64 -pie --script $(TOOLCHAIN)/link.x --eh-frame-hdr -L$(TOOLCHAIN)/lib -lc -lkernel \
               $(TOOLCHAIN)/lib/crt1.o
OBJS        := $(OBJDIR)/ember_ps4.o $(OBJDIR)/scrypt.o $(OBJDIR)/cJSON.o $(OBJDIR)/sqlite3.o
CJSON_REF   := 6d9f2443ab071f86e5d9b43025a40929ec41c46c
SQLITE_ZIP  := https://www.sqlite.org/2025/sqlite-amalgamation-3490100.zip
SQLITE_SHA3 := e7eb4cfb2d95626e782cfa748f534c74482f2c3c93f13ee828b9187ce05b2da7

all: $(CONTENT_ID).pkg

deps:
	mkdir -p deps
	curl -fsSL -o deps/cJSON.c https://raw.githubusercontent.com/DaveGamble/cJSON/$(CJSON_REF)/cJSON.c
	curl -fsSL -o deps/cJSON.h https://raw.githubusercontent.com/DaveGamble/cJSON/$(CJSON_REF)/cJSON.h
	curl -fsSL -o deps/sqlite.zip $(SQLITE_ZIP)
	python3 -c "import hashlib,sys; sys.exit(hashlib.sha3_256(open('deps/sqlite.zip','rb').read()).hexdigest() != '$(SQLITE_SHA3)')" \
		|| { echo "sqlite.zip doesn't match its published checksum"; rm deps/sqlite.zip; exit 1; }
	cd deps && unzip -joq sqlite.zip '*/sqlite3.c' '*/sqlite3.h' && rm sqlite.zip

$(CONTENT_ID).pkg: pkg.gp4
	$(PKGTOOL) pkg_build $< .

pkg.gp4: eboot.bin sce_sys/about/right.sprx sce_sys/param.sfo sce_sys/icon0.png sce_module/libc.prx sce_module/libSceFios2.prx
	$(TOOLCHAIN)/bin/linux/create-gp4 -out $@ --content-id=$(CONTENT_ID) --files "$^"

sce_sys/param.sfo: Makefile
	$(PKGTOOL) sfo_new $@
	$(PKGTOOL) sfo_setentry $@ APP_TYPE --type Integer --maxsize 4 --value 1
	$(PKGTOOL) sfo_setentry $@ APP_VER --type Utf8 --maxsize 8 --value '$(VERSION)'
	$(PKGTOOL) sfo_setentry $@ ATTRIBUTE --type Integer --maxsize 4 --value 0
	$(PKGTOOL) sfo_setentry $@ CATEGORY --type Utf8 --maxsize 4 --value 'gd'
	$(PKGTOOL) sfo_setentry $@ CONTENT_ID --type Utf8 --maxsize 48 --value '$(CONTENT_ID)'
	$(PKGTOOL) sfo_setentry $@ DOWNLOAD_DATA_SIZE --type Integer --maxsize 4 --value 0
	$(PKGTOOL) sfo_setentry $@ SYSTEM_VER --type Integer --maxsize 4 --value 0
	$(PKGTOOL) sfo_setentry $@ TITLE --type Utf8 --maxsize 128 --value '$(TITLE)'
	$(PKGTOOL) sfo_setentry $@ TITLE_ID --type Utf8 --maxsize 12 --value '$(TITLE_ID)'
	$(PKGTOOL) sfo_setentry $@ VERSION --type Utf8 --maxsize 8 --value '$(VERSION)'

eboot.bin: $(OBJS)
	$(LD) $(OBJS) -o $(OBJDIR)/ember.elf $(LDFLAGS)
	$(TOOLCHAIN)/bin/linux/create-fself -in=$(OBJDIR)/ember.elf -out=$(OBJDIR)/ember.oelf --eboot "eboot.bin" --paid 0x3800000000000011

$(OBJDIR)/sqlite3.o: deps/sqlite3.c
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS) $(SQLITE) -o $@ $<

$(OBJDIR)/cJSON.o: deps/cJSON.c
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS) -o $@ $<

$(OBJDIR)/%.o: %.c scrypt.h
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -rf $(OBJDIR) eboot.bin pkg.gp4 sce_sys/param.sfo $(CONTENT_ID).pkg

.PHONY: all deps clean
