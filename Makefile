# DSimmich: DSi Camera photos to Immich
# Build with BlocksDS: https://blocksds.skylyrac.net/docs/setup/

BLOCKSDS ?= /opt/blocksds/core

NAME := dsimmich
GAME_TITLE := DSimmich
GAME_SUBTITLE := DSi photos to Immich
GAME_AUTHOR := DSimmich

ARM7ELF := $(BLOCKSDS)/sys/arm7/main_core/arm7_dswifi.elf
LIBS := -ldswifi9 -lnds9
LIBDIRS := $(BLOCKSDS)/libs/dswifi \
           $(BLOCKSDS)/libs/libnds

include $(BLOCKSDS)/sys/default_makefiles/rom_arm9/Makefile
