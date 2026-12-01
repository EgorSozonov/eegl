CC ?= gcc
INTERNAL_CFLAGS = --std=c23 -gdwarf-5 -pthread -Wp,-D_FORTIFY_SOURCE=2 -fno-plt \
      -fstack-clash-protection -fno-stack-protector -fno-semantic-interposition \
      -fdebug-prefix-map=$(shell pwd)=.

# The debug flags
CFLAGS ?=  $(INTERNAL_CFLAGS) -Wall -Wextra -Wfatal-errors -O0 \
              -Wno-cpp -Werror=return-type -Wno-unused-function -Werror=pointer-compare \
              -MMD
# The release flags
RELEASE_CFLAGS = $(INTERNAL_CFLAGS) -O2

LDFLAGS ?= -L/usr/lib -Wl,-z,relro,-z,now

LIBS	= -lm -ltinfo

#
# Compiling Eegl, summary:
#
#	make
#	doas make install

#{{{ config

VIEWNAME	= view

srcdir = src

TAGPRG		= ctags

CPP		?= gcc -E
CPP_MM		= M
DEPEND_FLAGS_FILTER = | sed 's+-I */+-isystem /+g'

OBJDIR ?= ../.b/eegl

CROSS_COMPILING =
COMPILEDBY	=

INSTALLVIMDIFF	= installvimdiff
INSTALL_LANGS	= install-languages
INSTALL_TOOL_LANGS	= install-tool-languages

### Top directory for everything
PREFIX ?= /usr


### Prefix for location of data files
DATADIR		= ${datarootdir}

### Prefix for location of man pages
MANDIR		= ${datarootdir}/man

### If the *.po files are to be translated to *.mo files.
MAKEMO		= yes

MSGFMT		= msgfmt
MSGFMTCMD	= OLD_PO_FILE_INPUT=yes msgfmt --no-convert -v
MSGFMT_DESKTOP	= eegl.desktop
APP = eegl

#}}}
#{{{ 1. Edit this Makefile
#The defaults for Eegl should work on most machines, but you may want to uncomment some lines
#or make other changes below to tune it to your system, compiler or preferences. Uncommenting
#means that the '#' in the first column of a line is removed.

#	- Uncomment the line "CONF_OPT_X = --without-x" if you have X11 but
#	  want to disable using X11 libraries.	This speeds up starting Eegl,
#	  but the window title will not be set and the X11 selection can not be used.
#	- Uncomment one of the lines with --with-features= to enable a set of
#	  features (but not the interfaces just mentioned).
#	- Uncomment the line with --disable-gpm to disable gpm support
#	  even though you have gpm libraries and includes.
#	- Uncomment the line with --disable-sysmouse to disable sysmouse
#	  support even though you have /dev/sysmouse and includes.
#	- Edit the INTERLAL_CFLAGS and/or RELEASE_CFLAGS and/or CC if you have
#	  something very special or want to tune the optimizer.
#	- Search for the name of your system to see if it needs anything special.
#	- A few versions of make use '.include "file"' instead of 'include
#	  file'.  Adjust the include line below if yours does.
#
#{{{ 3. "make"
### Names of the programs and targets  {{{1
EEGLTARGET	= ../bin/$(APP)
VIEWTARGET	= $(VIEWNAME)$(LNKEXT)
EEGLDIFFNAME	= eegldiff
VIMDIFFTARGET	= $(EEGLDIFFNAME)$(LNKEXT)

#}}}
###{{{Installation directories

### DESTDIR	root of the installation tree.  This is prepended to the other
#		directories.  This directory must exist.
DESTDIR  ?= .

### Directory of the man pages
MAN1DIR = /man1

### Eegl version (adjusted by a script)
VIMMAJOR = 9
VIMMINOR = 1

#}}}
###{{{ Location of Eegl files (should not need to be changed)

VIMDIR = /vim
VIMRTDIR = /vim$(VIMMAJOR)$(VIMMINOR)
HELPSUBDIR = /doc
COLSUBDIR = /colors
SYNSUBDIR = /syntax
INDSUBDIR = /indent
AUTOSUBDIR = /autoload
IMPORTSUBDIR = /import
PLUGSUBDIR = /plugin
FTPLUGSUBDIR = /ftplugin
LANGSUBDIR = /lang
COMPSUBDIR = /compiler
KMAPSUBDIR = /keymap
MACROSUBDIR = /macros
PACKSUBDIR = /pack
SPELLSUBDIR = /spell
PRINTSUBDIR = /print
PODIR = po

### VIMLOC	common root of the Eegl files (all versions)
### VIMRTLOC	common root of the runtime Eegl files (this version)
### VIMRCLOC	compiled-in location for global [g]vimrc files (all versions)
### VIMRUNTIMEDIR  compiled-in location for runtime files (optional)
### HELPSUBLOC	location for help files
### COLSUBLOC	location for colorscheme files
### SYNSUBLOC	location for syntax files
### INDSUBLOC	location for indent files
### AUTOSUBLOC	location for standard autoload files
### IMPORTSUBLOC location for standard import files
### PLUGSUBLOC	location for standard plugin files
### FTPLUGSUBLOC  location for ftplugin files
### LANGSUBLOC	location for language files
### COMPSUBLOC	location for compiler files
### KMAPSUBLOC	location for keymap files
### MACROSUBLOC	location for macro files
### PACKSUBLOC	location for packages
### SPELLSUBLOC	location for spell files
### PRINTSUBLOC	location for PostScript files (prolog, latin1, ..)
### SCRIPTLOC	location for script files (menu.vim, bugreport.vim, ..)
### You can override these if you want to install them somewhere else.
### Edit feature.h for compile-time settings.
VIMLOC		= $(DATADIR)$(VIMDIR)
VIMRTLOC	= $(DATADIR)$(VIMDIR)$(VIMRTDIR)
VIMRCLOC	= $(VIMLOC)
HELPSUBLOC	= $(VIMRTLOC)$(HELPSUBDIR)
COLSUBLOC	= $(VIMRTLOC)$(COLSUBDIR)
SYNSUBLOC	= $(VIMRTLOC)$(SYNSUBDIR)
INDSUBLOC	= $(VIMRTLOC)$(INDSUBDIR)
AUTOSUBLOC	= $(VIMRTLOC)$(AUTOSUBDIR)
IMPORTSUBLOC	= $(VIMRTLOC)$(IMPORTSUBDIR)
PLUGSUBLOC	= $(VIMRTLOC)$(PLUGSUBDIR)
FTPLUGSUBLOC	= $(VIMRTLOC)$(FTPLUGSUBDIR)
LANGSUBLOC	= $(VIMRTLOC)$(LANGSUBDIR)
COMPSUBLOC	= $(VIMRTLOC)$(COMPSUBDIR)
KMAPSUBLOC	= $(VIMRTLOC)$(KMAPSUBDIR)
MACROSUBLOC	= $(VIMRTLOC)$(MACROSUBDIR)
PACKSUBLOC	= $(VIMRTLOC)$(PACKSUBDIR)
TOOLSSUBLOC	= $(VIMRTLOC)$(TOOLSSUBDIR)
SPELLSUBLOC	= $(VIMRTLOC)$(SPELLSUBDIR)
PRINTSUBLOC	= $(VIMRTLOC)$(PRINTSUBDIR)
SCRIPTLOC	= $(VIMRTLOC)

### Only set VIMRUNTIMEDIR when VIMRTLOC is set to a different location and
### the runtime directory is not below it.
#VIMRUNTIMEDIR = $(VIMRTLOC)

### Name of the defaults/evim/mswin file target.
VIM_DEFAULTS_FILE = $(DESTDIR)$(SCRIPTLOC)/defaults.vim

### Name of the menu file target.
SYS_MENU_FILE	= $(DESTDIR)$(SCRIPTLOC)/menu.vim
SYS_SYNMENU_FILE = $(DESTDIR)$(SCRIPTLOC)/synmenu.vim
SYS_DELMENU_FILE = $(DESTDIR)$(SCRIPTLOC)/delmenu.vim

### Name of the bugreport file target.
SYS_BUGR_FILE	= $(DESTDIR)$(SCRIPTLOC)/bugreport.vim

### Name of the file type detection file target.
SYS_FILETYPE_FILE = $(DESTDIR)$(SCRIPTLOC)/filetype.vim

### Name of the file type detection file target.
SYS_FTOFF_FILE	= $(DESTDIR)$(SCRIPTLOC)/ftoff.vim

### Name of the file type detection script file target.
SYS_SCRIPTS_FILE = $(DESTDIR)$(SCRIPTLOC)/scripts.vim

### Name of the ftplugin-on file target.
SYS_FTPLUGIN_FILE = $(DESTDIR)$(SCRIPTLOC)/ftplugin.vim

### Name of the ftplugin-off file target.
SYS_FTPLUGOF_FILE = $(DESTDIR)$(SCRIPTLOC)/ftplugof.vim

### Name of the indent-on file target.
SYS_INDENT_FILE = $(DESTDIR)$(SCRIPTLOC)/indent.vim

### Name of the indent-off file target.
SYS_INDOFF_FILE = $(DESTDIR)$(SCRIPTLOC)/indoff.vim

### Name of the option window script file target.
SYS_OPTWIN_FILE = $(DESTDIR)$(SCRIPTLOC)/optwin.vim

# Program to install the program in the target directory.  Could also be "mv".
INSTALL_PROG	= cp
#}}}
###{{{ Permissions for binaries

BINMOD = 755

### Permissions for man page
MANMOD = 644

### Permissions for help files
HELPMOD = 644

### Permissions for shell scripts
SCRIPTMOD = 755

### Permission for Eegl script files (menu.vim, bugreport.vim, ..)
VIMSCRIPTMOD = 644

### Permissions for all directories that are created
DIRMOD = 755

### Permissions for all other files that are created
FILEMOD = 644

# Where to copy the man and help files from
HELPSOURCE = ../runtime/doc

# Where to copy the script files from (menu, bugreport)
SCRIPTSOURCE = ../runtime

# Where to copy the colorscheme files from
COLSOURCE = ../runtime/colors

# Where to copy the syntax files from
SYNSOURCE = ../runtime/syntax

# Where to copy the indent files from
INDSOURCE = ../runtime/indent

# Where to copy the standard plugin files from
AUTOSOURCE = ../runtime/autoload

# Where to copy the standard import files from
IMPORTSOURCE = ../runtime/import

# Where to copy the standard plugin files from
PLUGSOURCE = ../runtime/plugin

# Where to copy the ftplugin files from
FTPLUGSOURCE = ../runtime/ftplugin

# Where to copy the macro files from
MACROSOURCE = ../runtime/macros

# Where to copy the package files from
PACKSOURCE = ../runtime/pack


# Where to look for language specific files
LANGSOURCE = ../runtime/lang

# Where to look for compiler files
COMPSOURCE = ../runtime/compiler

# Where to look for keymap files
KMAPSOURCE = ../runtime/keymap

# Where to look for print resource files
PRINTSOURCE = ../runtime/print

# Where to look translated README and LICENSE files
TRANSSOURCE = ../lang

################################################
##   no changes required below this line      ##
################################################

SHELL = /usr/bin/bash

PRE_DEFS = -iquote=src/h

ALL_FLAGS = $(PRE_DEFS) $(CFLAGS) $(PROFILE_FLAGS) $(SANITIZER_FLAGS) $(LEAK_FLAGS) \
   $(ABORT_FLAGS)


LINT_FLAGS = -DLINT -I. $(PRE_DEFS) -Dinline= -D__extension__= -Dalloca=alloca

LINT_EXTRA = -D"__attribute__(x)="

DEPEND_FLAGS =  -DDEPEND $(LINT_FLAGS)

ALL_LIBS = \
    $(LIBS) \
    $(PROFILE_LIBS) \
    $(SANITIZER_LIBS) \
    $(LEAK_LIBS)

# abbreviations
DEST_BIN = $(DESTDIR)$(PREFIX)/share
DEST_VIM = $(DESTDIR)$(VIMLOC)
DEST_RT = $(DESTDIR)$(VIMRTLOC)
DEST_HELP = $(DESTDIR)$(HELPSUBLOC)
DEST_COL = $(DESTDIR)$(COLSUBLOC)
DEST_SYN = $(DESTDIR)$(SYNSUBLOC)
DEST_IND = $(DESTDIR)$(INDSUBLOC)
DEST_AUTO = $(DESTDIR)$(AUTOSUBLOC)
DEST_IMPORT = $(DESTDIR)$(IMPORTSUBLOC)
DEST_PLUG = $(DESTDIR)$(PLUGSUBLOC)
DEST_LANG = $(DESTDIR)$(LANGSUBLOC)
DEST_COMP = $(DESTDIR)$(COMPSUBLOC)
DEST_KMAP = $(DESTDIR)$(KMAPSUBLOC)
DEST_MACRO = $(DESTDIR)$(MACROSUBLOC)
DEST_PACK = $(DESTDIR)$(PACKSUBLOC)
DEST_SCRIPT = $(DESTDIR)$(SCRIPTLOC)
DEST_MAN_TOP = $(DESTDIR)$(MANDIR)

# We assume that the ".../man/xx/man1/" directory is for latin1 manual pages.
# Some systems use UTF-8, but these should find the ".../man/xx.UTF-8/man1/"
# directory first.
DEST_MAN = $(DEST_MAN_TOP)$(MAN1DIR)
DEST_MAN_RU = $(DEST_MAN_TOP)/ru.KOI8-R$(MAN1DIR)
DEST_MAN_RU_U = $(DEST_MAN_TOP)/ru.UTF-8$(MAN1DIR)


#}}}
#{{{sources

BASIC_SRC_NO_DIR = \
   book.c \
   data.c \
   diff.c \
   do.c \
   draw.c \
   eval.c \
   fileio.c \
   hilite.c \
   input.c \
   location.c \
   message.c \
   motor.c \
   option.c \
   portal.c \
   regexp.c \
   script.c \
   strings.c \
   tag.c \
   term.c \
   ui.c \
   wheel.c \
   window.c

BASIC_SRC = $(addprefix src/, $(BASIC_SRC_NO_DIR))
BASIC_HEADERS:=$(addprefix src/h/, $(BASIC_SRC_NO_DIR:.c=.h))

SRC =	$(BASIC_SRC)


# All sources, also the ones that are not configured
ALL_LOCAL_SRC = $(BASIC_SRC)
ALL_SRC = $(ALL_LOCAL_SRC)

# Which files to check with lint.  Select one of these three lines.
LINT_SRC = $(ALL_SRC)

ALL_OBJ = \
 $(OBJDIR)/book.o \
 $(OBJDIR)/data.o \
 $(OBJDIR)/diff.o \
 $(OBJDIR)/do.o \
 $(OBJDIR)/draw.o \
 $(OBJDIR)/eval.o \
 $(OBJDIR)/fileio.o \
 $(OBJDIR)/hilite.o \
 $(OBJDIR)/input.o \
 $(OBJDIR)/location.o \
 $(OBJDIR)/motor.o \
 $(OBJDIR)/strings.o \
 $(OBJDIR)/main.o \
 $(OBJDIR)/message.o \
 $(OBJDIR)/option.o \
 $(OBJDIR)/portal.o \
 $(OBJDIR)/regexp.o \
 $(OBJDIR)/script.o \
 $(OBJDIR)/tag.o \
 $(OBJDIR)/term.o \
 $(OBJDIR)/ui.o \
 $(OBJDIR)/wheel.o \
 $(OBJDIR)/window.o


# Default target is making the executable
all: $(EEGLTARGET) languages


MUSL_STUFF:=-static-pie -nostdinc -I/usr/lib/musl/include \
   -B/usr/lib/musl/lib -lgcc

# Run the script to generate the Command lookup table and the normal/visual mode command lookup
# tables. This only needs to be run when command has been added or changed.
# If this fails because you don't have Eegl yet, first build and install Eegl without changes.
indices: src/commands.h src/actions.h
	$(CC) -iquote src $(INDICES_FLAGS) $(MUSL_STUFF) -o $(OBJDIR)/indexGenerator dev/indexGenerator.c
	$(OBJDIR)/indexGenerator actions
	$(OBJDIR)/indexGenerator commands
	$(OBJDIR)/indexGenerator options

BETTERC:=$(OBJDIR)/betterc

$(BETTERC): dev/betterc.c ##Better C: codegen for headers & generics
	$(CC) --std=c23 -Wall  -o $(OBJDIR)/betterc $(MUSL_STUFF) \
   dev/betterc.c

$(BASIC_HEADERS): src/h/%.h : src/%.c
	$(OBJDIR)/betterc $< > $@

better: $(BETTERC) $(BASIC_HEADERS)

# The normal command to compile a .c file to its .o file.
# Without or with ALL_FLAGS.
COMPILE = $(CC) -c $(ALL_FLAGS)
CClink = $(CC)

#}}}

# MAIN.

$(EEGLTARGET): $(ALL_OBJ) ##LINK the target for running or debugging
	$(CClink) $(LDFLAGS) -o $(EEGLTARGET) $(ALL_OBJ) $(ALL_LIBS)
	@echo "         E E G L               "
	@echo "         .^^~-.                "
	@echo '         / ,__`)               '
	@echo "        |   \o/|'--.           "
	@echo "  BUILD  \     /___ \ SUCCESS! "
	@echo "         |     '---\/          "
	@echo "         /     \               "
	@echo "        / ,  ,  \              "
	@echo "        \`-'--'--'             "
	@echo "                               "

# Build the language specific files if they were unpacked.
# Generate the converted .mo files separately, it's no problem if this fails.
languages:
	@if test -n "$(MAKEMO)" -a -f $(PODIR)/Makefile; then \
		cd $(PODIR); \
		  CC="$(CC)" make prefix=$(DESTDIR)$(prefix) originals; \
	fi
	-@if test -n "$(MAKEMO)" -a -f $(PODIR)/Makefile; then \
		cd $(PODIR); \
		  CC="$(CC)" make prefix=$(DESTDIR)$(prefix) converted; \
	fi

# Update the *.po files for changes in the sources.  Only run manually.
update-po:
	cd $(PODIR); CC="$(CC)" $(MAKE) prefix=$(DESTDIR)$(prefix) update-po

notags:
	/usr/bin/rm -f src/.tags

# Note: tags is made for the currently configured version.
# You can ignore error messages for missing files.
tags: notags
	$(TAGPRG) -R --tag-relative=always -f src/.tags src/*.c src/*.h

# Build the cscope database.
# This may search more files than necessary.
.PHONY: cscope csclean all indices better update-po

csclean:
	-rm -vf cscope.out
cscope.out:
	cscope -bv ./*.[ch] src/h/*.h
cscope: csclean cscope.out  ;

# Make a hilite file for types.  Requires Exuberant ctags and awk
types: types.vim
types.vim: $(TAGS_FILES)
	ctags --c-kinds=gstu -o- $(TAGS_FILES) |\
		awk 'BEGIN{printf("syntax keyword Type\t")}\
			{printf("%s ", $$1)}END{print ""}' > $@
	echo "syn keyword Constant OK FAIL TRUE FALSE MAYBE" >> $@




#{{{ 5. "make install"
# If the new Eegl seems to be working OK you can install it and the documentation in the
# appropriate location. The default is
#	"/usr/local".  Change "prefix" below to change the location.
#	Note that any existing executable is removed or overwritten.  If you
#	want to keep it you will have to make a backup copy first.
#	The runtime files are in a different directory for each version.  You
#	might want to delete an older version.
#	If you don't want to install everything, there are other targets:
#		make installEegl		installs Eegl
#		make installEeglBin	only installs the Eegl executable
#		make installruntime	installs most of the runtime files
#		make installrtbase	only installs the Eegl help and runtime files
#		make installlinks	only installs the Eegl binary links
#		make installmanlinks	only installs the Eegl manpage links
#		make installmacros	only installs the Eegl macros
#		make installpack	only installs the packages
#		make installtutor	only installs the Eegl tutor files
#		make installspell	only installs the spell files
#	If you install Eegl, not to install for real but to prepare a package
#	or RPM, set DESTDIR to the root of the tree.
#

# Argument for running ctags.
TAGS_FILES = *.c *.h

# LINT - for running lint
#  For standard Unix lint
LINT = lint
LINT_OPTIONS = -beprxzF
#  For splint
#  It doesn't work well, crashes on include files and non-ascii characters.
#LINT = splint
#LINT_OPTIONS = +unixlib -weak -macrovarprefixexclude -showfunc -linelen 9999

# PROFILING - Uncomment the next two lines to do profiling with gcc and gprof.
# Might not work with GUI or Perl.
# After running Eegl see the profile result with: gprof vim gmon.out | vim -
# Need to recompile everything after changing this: "make clean" "make".
#PROFILE_FLAGS = -pg -g -DWE_ARE_PROFILING
#PROFILE_LIBS = -pg

# GCC 5 and later need the -no-pie argument.
#PROFILE_LIBS = -pg -no-pie

# For unknown reasons adding "-lc" fixes a linking problem with some versions
# of GCC.  That's probably a bug in the "-pg" implementation.
#PROFILE_LIBS = -pg -lc

#Uncomment the next lines to compile Eegl on GCC with the address sanitizer (asan) and with the
#undefined sanitizer.
#You should also use -DEXITFREE to avoid false reports.
#May make Eegl twice as slow.  Errors are reported on stderr.
#More at: https://code.google.com/p/address-sanitizer/
#Useful environment variables:
# $ export ASAN_OPTIONS="print_stacktrace=1 log_path=asan"
# $ export LSAN_OPTIONS="suppressions=`pwd`/tests/lsan-suppress.txt"
# When running tests output can be found in tests/asan.*
#SANITIZER_FLAGS = -g -O0 -fsanitize-recover=all \
#		   -fsanitize=address -fsanitize=undefined \
#		   -fno-omit-frame-pointer

#Similarly when compiling with clang and using ubsan.
#$ export UBSAN_OPTIONS="print_stacktrace=1 log_path=ubsan"
#$ export LSAN_OPTIONS="suppressions=`pwd`/tests/lsan-suppress.txt"
#When running tests output can be found in tests/ubsan.*
#SANITIZER_FLAGS = -g -O0  -fsanitize-recover=all -fsanitize=address -fsanitize=undefined -fno-omit-frame-pointer

SANITIZER_LIBS = $(SANITIZER_FLAGS)

#MEMORY LEAK DETECTION
#Requires installing the ccmalloc library.
#Configuration is in the .ccmalloc or ~/.ccmalloc file.
#Doesn't work very well, since memory linked to from global variables
#(in libraries) is also marked as leaked memory.
#LEAK_FLAGS = -DEXITFREE
#LEAK_LIBS = -lccmalloc

# Uncomment this line to have Eegl call abort() when an internal error is
# detected. Useful when using a tool to find errors.
#ABORT_FLAGS = -DABORT_ON_INTERNAL_ERROR


INDICES_FLAGS	= --std=c17 -Wfatal-errors -g3 -O0 -Wno-cpp -Werror=return-type

DEPEND_FLAGS_FILTER = | sed 's;-I */;-isystem /;g'

### Line break character as octal number for "tr"
NL		= "\\012"


# Make sure that "make first" will run "make all" once configure has done its
# work.  This is needed when using the Makefile in the top directory.
first: all


# Include the configuration choices first, so we can override everything
# below. As shipped, this file contains a target that causes to run
# configure. Once configure was run, this file contains a list of
# make variables with predefined values instead. Thus any second invocation
# of make, will build Eegl.


# Often used for GCC: mixed optimizing, lot of optimizing, debugging
#C_FLAGS = -g -O2 -fno-strength-reduce -Wall -Wshadow -Wmissing-prototypes
#C_FLAGS = -g -DDEBUG -Wall -Wshadow -Wmissing-prototypes
#C_FLAGS = -g -O2 '-DSTARTUPTIME="vimstartup"' -fno-strength-reduce -Wall -Wmissing-prototypes

# Use this with GCC to check for mistakes, unused arguments, etc.
# Note: If you use -Wextra and get warnings in GTK code about function
#       parameters, you can add -Wno-cast-function-type (but not with clang)
#C_FLAGS = -g -Wall -Wextra -Wshadow -Wmissing-prototypes -Wunreachable-code -Wno-cast-function-type -Wno-deprecated-declarations -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=1
#C_FLAGS = -g -Wall -Wextra -Wshadow -Wmissing-prototypes -Wunreachable-code -Wno-deprecated-declarations -D_REENTRANT -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=1
# Add -Wpedantic to find // comments and other C99 constructs.
#C_FLAGS = -g -Wall -Wextra -Wshadow -Wmissing-prototypes -Wpedantic -Wunreachable-code -Wunused-result -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=1
#C_FLAGS = -g -O2 -Wall -Wextra -Wshadow -Wmissing-prototypes -Wpedantic -Wunreachable-code -Wno-cast-function-type -Wunused-result -Wno-deprecated-declarations -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=1


# }}}

# install targets

install_normal: installEegl $(INSTALL_LANGS) install-icons

installEegl: installEeglBin \
		installruntime installlinks installmanlinks

#
# Avoid overwriting an existing executable, somebody might be running it and
# overwriting it could cause it to crash.  Deleting it is OK, it won't be
# really deleted until all running processes for it have exited.  It is
# renamed first, in case the deleting doesn't work.
#
# If you want to keep an older version, rename it before running "make
# install".
#
installEeglBin: $(EEGLTARGET) $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/share
	-if test -f $(DEST_BIN)/$(EEGLTARGET); then \
	  mv -f $(DEST_BIN)/$(EEGLTARGET) $(DEST_BIN)/eegl.rm; \
	  rm -f $(DEST_BIN)/eegl.rm; \
	fi
	$(INSTALL_PROG) $(EEGLTARGET) $(DEST_BIN)
	strip $(DEST_BIN)/$(EEGLTARGET)
	chmod $(BINMOD) $(DEST_BIN)/$(EEGLTARGET)
# may create a link to the new executable from /usr/bin/vi
	-$(LINKIT)

# Long list of arguments for the shell script that installs the manual pages
# for one language.
INSTALLMANARGS = $(VIMLOC) $(SCRIPTLOC) $(VIMRCLOC) $(HELPSOURCE) $(MANMOD) \
      eegl $(EEGLDIFFNAME) $(EEEGLNAME)

# Install most of the runtime files
installruntime: installrtbase installmacros installpack installtutor installspell

# Install the help files; first adjust the contents for the final location.
# Also install most of the other runtime files.
installrtbase: $(HELPSOURCE)/vim.1 $(DEST_VIM) $(EEGLTARGET) $(DEST_RT) \
		$(DEST_HELP) $(DEST_COL) \
		$(DEST_SYN) $(DEST_SYN)/modula2 $(DEST_SYN)/modula2/opt $(DEST_SYN)/shared \
		$(DEST_IND)  \
		$(DEST_AUTO) $(DEST_AUTO)/dist $(DEST_AUTO)/xml \
		$(DEST_AUTO)/rust $(DEST_AUTO)/cargo \
		$(DEST_IMPORT) $(DEST_IMPORT)/dist \
		$(DEST_PLUG) \
	       	$(DEST_TUTOR) $(DEST_TUTOR)/en $(DEST_TUTOR)/it $(DEST_TUTOR)/sr \
		$(DEST_TUTOR)/ru \
		 $(DEST_COMP)
	-$(SHELL) ./installman.sh install $(DEST_MAN) "" $(INSTALLMANARGS)
# Generate the help tags with ":helptags" to handle all languages.
# Move the distributed tags file aside and restore it, to avoid it being
# different from the repository.
	cd $(HELPSOURCE); if test -z "$(CROSS_COMPILING)" -a -f tags; then \
		mv -f tags tags.dist; fi
	@echo generating help tags
	-@BUILD_DIR=`pwd`; cd $(HELPSOURCE); if test -z "$(CROSS_COMPILING)"; then \
		$(MAKE) VIMPROG="$$BUILD_DIR/$(EEGLTARGET)" vimtags; fi
	cd $(HELPSOURCE); \
		files=`ls *.txt tags`; \
		files="$$files `ls *.??x tags-?? 2>/dev/null || true`"; \
		cp $$files  $(DEST_HELP); \
		cd $(DEST_HELP); \
		chmod $(HELPMOD) $$files
	cp  $(HELPSOURCE)/*.pl $(DEST_HELP)
	cd $(HELPSOURCE); if test -f tags.dist; then mv -f tags.dist tags; fi
# install the defaults/evim/mswin file
	cp $(SCRIPTSOURCE)/defaults.vim $(VIM_DEFAULTS_FILE)
	chmod $(VIMSCRIPTMOD) $(VIM_DEFAULTS_FILE)
	cp $(SCRIPTSOURCE)/evim.vim $(EVIM_FILE)
	chmod $(VIMSCRIPTMOD) $(EVIM_FILE)
	cp $(SCRIPTSOURCE)/mswin.vim $(MSWIN_FILE)
	chmod $(VIMSCRIPTMOD) $(MSWIN_FILE)
# install the bugreport file
	cp $(SCRIPTSOURCE)/bugreport.vim $(SYS_BUGR_FILE)
	chmod $(VIMSCRIPTMOD) $(SYS_BUGR_FILE)
# install the example vimrc files
	cp $(SCRIPTSOURCE)/vimrc_example.vim $(DEST_SCRIPT)
	chmod $(VIMSCRIPTMOD) $(DEST_SCRIPT)/vimrc_example.vim
	chmod $(VIMSCRIPTMOD) $(DEST_SCRIPT)/gvimrc_example.vim
# install the file type detection files
	cp $(SCRIPTSOURCE)/filetype.vim $(SYS_FILETYPE_FILE)
	chmod $(VIMSCRIPTMOD) $(SYS_FILETYPE_FILE)
	cp $(SCRIPTSOURCE)/ftoff.vim $(SYS_FTOFF_FILE)
	chmod $(VIMSCRIPTMOD) $(SYS_FTOFF_FILE)
	cp $(SCRIPTSOURCE)/scripts.vim $(SYS_SCRIPTS_FILE)
	chmod $(VIMSCRIPTMOD) $(SYS_SCRIPTS_FILE)
	cp $(SCRIPTSOURCE)/ftplugin.vim $(SYS_FTPLUGIN_FILE)
	chmod $(VIMSCRIPTMOD) $(SYS_FTPLUGIN_FILE)
	cp $(SCRIPTSOURCE)/ftplugof.vim $(SYS_FTPLUGOF_FILE)
	chmod $(VIMSCRIPTMOD) $(SYS_FTPLUGOF_FILE)
	cp $(SCRIPTSOURCE)/indent.vim $(SYS_INDENT_FILE)
	chmod $(VIMSCRIPTMOD) $(SYS_INDENT_FILE)
	cp $(SCRIPTSOURCE)/indoff.vim $(SYS_INDOFF_FILE)
	chmod $(VIMSCRIPTMOD) $(SYS_INDOFF_FILE)
	cp $(SCRIPTSOURCE)/optwin.vim $(SYS_OPTWIN_FILE)
	chmod $(VIMSCRIPTMOD) $(SYS_OPTWIN_FILE)
# install README and LICENCE files
	cp ../README.txt $(DEST_RT)
	chmod $(HELPMOD) $(DEST_RT)/README.txt
	cp ../LICENSE $(DEST_RT)
	chmod $(HELPMOD) $(DEST_RT)/LICENSE
# install the colorscheme files
	cd $(COLSOURCE); cp -r *.vim lists tools README.txt $(DEST_COL)
	cd $(DEST_COL); chmod $(DIRMOD) lists tools
	cd $(DEST_COL); chmod $(HELPMOD) *.vim README.txt lists/*.vim tools/*.vim
# install the syntax files
	cd $(SYNSOURCE); cp *.vim README.txt $(DEST_SYN)
	cd $(DEST_SYN); chmod $(HELPMOD) *.vim README.txt
	cd $(SYNSOURCE)/shared; cp *.vim README.txt $(DEST_SYN)/shared
	cd $(DEST_SYN)/shared; chmod $(HELPMOD) *.vim README.txt
	cd $(SYNSOURCE)/modula2/opt; cp *.vim $(DEST_SYN)/modula2/opt
	cd $(DEST_SYN)/modula2/opt; chmod $(HELPMOD) *.vim
# install the indent files
	cd $(INDSOURCE); cp *.vim README.txt $(DEST_IND)
	cd $(DEST_IND); chmod $(HELPMOD) *.vim README.txt
# install the standard autoload files
	cd $(AUTOSOURCE); cp *.vim README.txt $(DEST_AUTO)
	cd $(DEST_AUTO); chmod $(HELPMOD) *.vim README.txt
	cd $(AUTOSOURCE)/dist; cp *.vim $(DEST_AUTO)/dist
	cd $(DEST_AUTO)/dist; chmod $(HELPMOD) *.vim
	cd $(AUTOSOURCE)/xml; cp *.vim $(DEST_AUTO)/xml
	cd $(DEST_AUTO)/xml; chmod $(HELPMOD) *.vim
	cd $(AUTOSOURCE)/cargo; cp *.vim $(DEST_AUTO)/cargo
	cd $(DEST_AUTO)/cargo; chmod $(HELPMOD) *.vim
	cd $(AUTOSOURCE)/rust; cp *.vim $(DEST_AUTO)/rust
	cd $(DEST_AUTO)/rust; chmod $(HELPMOD) *.vim
# install the standard import files
	cd $(IMPORTSOURCE)/dist; cp *.vim $(DEST_IMPORT)/dist
	cd $(DEST_IMPORT)/dist; chmod $(HELPMOD) *.vim
# install the standard plugin files
	cd $(PLUGSOURCE); cp *.vim README.txt $(DEST_PLUG)
	cd $(DEST_PLUG); chmod $(HELPMOD) *.vim README.txt
# install the compiler files
	cd $(COMPSOURCE); cp *.vim README.txt $(DEST_COMP)
	cd $(DEST_COMP); chmod $(HELPMOD) *.vim README.txt

installmacros: $(DEST_VIM) $(DEST_RT) $(DEST_MACRO)
	cp -r $(MACROSOURCE)/* $(DEST_MACRO)
	chmod $(DIRMOD) `find $(DEST_MACRO) -type d -print`
	chmod $(FILEMOD) `find $(DEST_MACRO) -type f -print`
# When using CVS some CVS directories might have been copied.
# Also delete AAPDIR and *.info files.
	cvs=`find $(DEST_MACRO) \( -name CVS -o -name AAPDIR -o -name "*.info" \) -print`; \
	      if test -n "$$cvs"; then \
		 rm -rf $$cvs; \
	      fi

installpack: $(DEST_VIM) $(DEST_RT) $(DEST_PACK)
	cp -r $(PACKSOURCE)/* $(DEST_PACK)
	chmod $(DIRMOD) `find $(DEST_PACK) -type d -print`
	chmod $(FILEMOD) `find $(DEST_PACK) -type f -print`


installtutor: $(DEST_RT) $(DEST_TUTOR)/en $(DEST_TUTOR)/it $(DEST_TUTOR)/sr $(DEST_TUTOR)/ru
	-cp $(TUTORSOURCE)/README* $(TUTORSOURCE)/tutor* $(DEST_TUTOR)
	-cp $(TUTORSOURCE)/en/* $(DEST_TUTOR)/en/
	-cp $(TUTORSOURCE)/it/* $(DEST_TUTOR)/it/
	-cp $(TUTORSOURCE)/ru/* $(DEST_TUTOR)/ru/
	-cp $(TUTORSOURCE)/sr/* $(DEST_TUTOR)/sr/
	-rm -f $(DEST_TUTOR)/*.info
	chmod $(HELPMOD) $(DEST_TUTOR)/*
	chmod $(DIRMOD) $(DEST_TUTOR)/en
	chmod $(DIRMOD) $(DEST_TUTOR)/it
	chmod $(DIRMOD) $(DEST_TUTOR)/ru
	chmod $(DIRMOD) $(DEST_TUTOR)/sr

# install the language specific files, if they were unpacked
install-languages: languages $(DEST_LANG) $(DEST_KMAP) $(DEST_RT)
	-$(SHELL) ./installman.sh install $(DEST_MAN_DA) "-da" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_DA_I) "-da" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_DA_U) "-da.UTF-8" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_DE) "-de" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_DE_I) "-de" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_DE_U) "-de.UTF-8" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_FR) "-fr" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_FR_I) "-fr" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_FR_U) "-fr.UTF-8" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_IT) "-it" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_IT_I) "-it" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_IT_U) "-it.UTF-8" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_JA_U) "-ja.UTF-8" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_PL) "-pl" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_PL_I) "-pl" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_PL_U) "-pl.UTF-8" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_RU) "-ru" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_RU_U) "-ru.UTF-8" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_TR) "-tr" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_TR_I) "-tr" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh install $(DEST_MAN_TR_U) "-tr.UTF-8" $(INSTALLMANARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_DA) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_DA_I) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_DA_U) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_DE) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_DE_I) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_DE_U) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_FR) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_FR_I) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_FR_U) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_IT) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_IT_I) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_IT_U) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_JA_U) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_PL) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_PL_I) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_PL_U) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_RU) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_RU_U) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_TR) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_TR_I) $(INSTALLMLARGS)
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN_TR_U) $(INSTALLMLARGS)
	if test -n "$(MAKEMO)" -a -f $(PODIR)/Makefile; then \
	   cd $(PODIR); $(MAKE) prefix=$(DESTDIR)$(prefix) LOCALEDIR=$(DEST_LANG) \
	   FILEMOD=$(FILEMOD) install; \
	fi
	if test -d $(LANGSOURCE); then \
	   cp $(LANGSOURCE)/README.txt $(LANGSOURCE)/*.vim $(DEST_LANG); \
	   chmod $(FILEMOD) $(DEST_LANG)/README.txt $(DEST_LANG)/*.vim; \
	fi
	if test -d $(KMAPSOURCE); then \
	   cp $(KMAPSOURCE)/README.txt $(KMAPSOURCE)/*.vim $(DEST_KMAP); \
	   chmod $(FILEMOD) $(DEST_KMAP)/README.txt $(DEST_KMAP)/*.vim; \
	fi
# Installing translated README and LICENSE files
	if test -d $(TRANSSOURCE) ; then \
	  if test -n "$(LANG)" ; then \
	    lngusr=$${LANG%%.*} ; \
	  elif test -n "$(LANGUAGE)" ; then \
	    lngusr=$${LANGUAGE%%:*} ; \
	  elif test -n "$(LC_MESSAGES)" ; then \
	    lngusr=$${LC_MESSAGES%%.*} ; \
	  fi; \
	  if test "$$lngusr" = "zh_TW" -o "$$lngusr" = "zh_CN" -o "$$lngusr" = "pt_BR" ; then \
	    lngusr=`echo $$lngusr | tr '[:upper:]' '[:lower:]'` ; \
	  elif test -n "$$lngusr" -a "$$lngusr" != "C" -a "$$lngusr" != "POSIX" ; then \
	    lngusr=$${lngusr%%_*} ; \
	  fi ; \
	  if test -f $(TRANSSOURCE)/README.$$lngusr.txt ; then \
	    cp $(TRANSSOURCE)/README.$$lngusr.txt $(DEST_RT) ; \
	    chmod $(HELPMOD) $(DEST_RT)/README.$$lngusr.txt ; \
	  fi ; \
	  if test -f $(TRANSSOURCE)/LICENSE.$$lngusr.txt ; then \
	    cp $(TRANSSOURCE)/LICENSE.$$lngusr.txt $(DEST_RT) ; \
	    chmod $(HELPMOD) $(DEST_RT)/LICENSE.$$lngusr.txt ; \
	  fi ; \
	fi

$(HELPSOURCE)/eegl.1 $(MACROSOURCE) $(TOOLSSOURCE):
	@echo Runtime files not found.
	@echo You need to unpack the runtime archive before running "make install".
	test -f error

$(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/share \
    $(DEST_VIM) $(DEST_RT) $(DEST_HELP) \
    $(DEST_COL) $(DEST_SYN) $(DEST_SYN)/shared \
    $(DEST_IND) \
    $(DEST_LANG) $(DEST_KMAP) $(DEST_COMP) $(DEST_MACRO) \
    $(DEST_PACK)  \
    $(DEST_AUTO) $(DEST_AUTO)/dist $(DEST_AUTO)/xml \
    $(DEST_AUTO)/cargo $(DEST_AUTO)/rust \
    $(DEST_IMPORT) $(DEST_IMPORT)/dist $(DEST_PLUG):
	mkdir -p $@
	-chmod $(DIRMOD) $@

# Create links from various names to vim.  This is only done when the links
# (or executables with the same name) don't exist yet.
installlinks: $(DEST_BIN)/$(VIEWTARGET) \
			$(DEST_BIN)/$(REEGLTARGET) \
			$(DEST_BIN)/$(RVIEWTARGET) \
			$(INSTALLVIMDIFF)

installvimdiff: $(DEST_BIN)/$(VIMDIFFTARGET)

$(DEST_BIN)/$(VIEWTARGET): $(DEST_BIN)
	cd $(DEST_BIN); ln -s $(EEGLTARGET) $(VIEWTARGET)


$(DEST_BIN)/$(EEGLDIFFTARGET): $(DEST_BIN)
	cd $(DEST_BIN); ln -s $(EEGLTARGET) $(VIMDIFFTARGET)

# Create links for the manual pages with various names to Eegl. This is only
# done when the links (or manpages with the same name) don't exist yet.

INSTALLMLARGS = eegl $(EEGLDIFFNAME) $(EEEGLNAME)

installmanlinks:
	-$(SHELL) ./installml.sh install "$(GUI_MAN_TARGETS)" \
		$(DEST_MAN) $(INSTALLMLARGS)

uninstall: uninstall_runtime
	-rm -f $(DEST_BIN)/$(EEGLTARGET)
	-rm -f $(DEST_BIN)/$(REEGLTARGET) $(DEST_BIN)/$(RVIEWTARGET)
	-rm -f $(DEST_BIN)/$(RGEEGLTARGET) $(DEST_BIN)/$(RGVIEWTARGET)
	-rm -f $(DEST_BIN)/$(VIMDIFFTARGET) $(DEST_BIN)/$(GVIMDIFFTARGET)
	-rm -f $(DEST_BIN)/$(EEEGLTARGET) $(DEST_BIN)/$(EVIEWTARGET)

# Note: the "rmdir" will fail if any files were added after "make install"
uninstall_runtime:
	-$(SHELL) ./installman.sh uninstall $(DEST_MAN) "" $(INSTALLMANARGS)
	-$(SHELL) ./installman.sh uninstall $(DEST_MAN_RU) "" $(INSTALLMANARGS)
#	This will fail when other Eegl versions are installed, no worries.
	-rmdir $(DEST_VIM)

LINKEDFILES = ../*.[chm] ../*.cc ../*.in ../*.sh ../*.xs ../*.xbm ../gui_gtk_res.xml ../toolcheck \
   ../h ../libvterm ../install-sh ../Make_all.mak


distclean: clean scratch
	-rm -f tags

dist: distclean
	@echo
	@echo Making the distribution has to be done in the top directory


# Run lint.  Clean up the *.ln files that are sometimes left behind.
lint:
	$(LINT) $(LINT_OPTIONS) $(LINT_FLAGS) $(LINT_EXTRA) $(LINT_SRC)
	-rm -f *.ln

# Check dosinst.c with lint.
lintinstall:
	$(LINT) $(LINT_OPTIONS) -DWIN32 -DUNIX_LINT dosinst.c
	-rm -f dosinst.ln

###########################################################################

.c.o:
	$(COMPILE) $<


#All the object files are put in the "$(OBJDIR)" directory.  Since not all make
#commands understand putting object files in another directory, it must be
#specified for each file separately.

$(OBJDIR): $(OBJDIR)/.dirstamp

$(OBJDIR)/.dirstamp:
	mkdir -p $(OBJDIR)
	touch $(OBJDIR)/.dirstamp

# All object files depend on the objects directory, so that parallel make
# works.  Can't depend on the directory itself, its timestamp changes all the time.
$(ALL_OBJ): $(OBJDIR)/.dirstamp

$(OBJDIR)/%.o: src/%.c
	$(COMPILE) -o $@ $<

$(OBJDIR)/main.o: main.c
	$(COMPILE) -o $@ $<


###############################################################################
### (automatically generated by 'make depend')
### Dependencies:
$(OBJDIR)/book.o: src/book.c src/eegl.h
$(OBJDIR)/data.o: src/data.c src/eegl.h \
 src/commands.h
$(OBJDIR)/diff.o: src/diff.c src/eegl.h src/commands.h
$(OBJDIR)/do.o: src/do.c src/eegl.h \
 src/commands.h
$(OBJDIR)/draw.o: src/draw.c src/eegl.h \
 src/commands.h
$(OBJDIR)/eval.o: src/eval.c src/eegl.h \
 src/commands.h
$(OBJDIR)/fileio.o: src/fileio.c src/eegl.h \
 src/commands.h
$(OBJDIR)/input.o: src/input.c src/eegl.h \
 src/commands.h
$(OBJDIR)/hilite.o: src/hilite.c src/eegl.h \
 src/commands.h
$(OBJDIR)/location.o: src/location.c src/eegl.h \
 src/commands.h
$(OBJDIR)/motor.o: src/motor.c src/eegl.h \
 src/commands.h
$(OBJDIR)/message.o: src/message.c src/eegl.h \
 src/commands.h
$(OBJDIR)/wheel.o: src/wheel.c src/eegl.h \
 src/commands.h src/actions.h src/indices/actions.h
$(OBJDIR)/option.o: src/option.c src/eegl.h \
 src/commands.h
$(OBJDIR)/portal.o: src/portal.c src/eegl.h \
 src/commands.h
$(OBJDIR)/regexp.o: src/regexp.c src/eegl.h \
 src/commands.h
$(OBJDIR)/script.o: src/script.c src/eegl.h \
 src/commands.h
$(OBJDIR)/strings.o: src/strings.c src/eegl.h \
 src/commands.h src/base.h
$(OBJDIR)/syntax.o: src/syntax.c src/eegl.h \
 src/commands.h
$(OBJDIR)/tag.o: src/tag.c src/eegl.h \
 src/commands.h
$(OBJDIR)/term.o: src/term.c src/eegl.h \
 src/commands.h
$(OBJDIR)/ui.o: src/ui.c src/eegl.h \
 src/commands.h
$(OBJDIR)/ui.o: src/ui.c src/eegl.h \
 src/commands.h
$(OBJDIR)/window.o: src/window.c src/eegl.h src/commands.h
$(OBJDIR)/main.o: main.c src/eegl.h
#}}}

package: ##Create a package for Arch Linux by building a specific version
	package/package.sh $(APP) $(OBJDIR) $(VERSION)

