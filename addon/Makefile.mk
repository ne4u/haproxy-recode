# Pulled in by HAProxy's Makefile through EXTRA_MAKE=<path to this directory>.
RECODE_DIR := $(patsubst %/,%,$(dir $(lastword $(MAKEFILE_LIST))))
OPTIONS_OBJS += $(addprefix $(RECODE_DIR)/,filter.o config.o static.o pool.o encode.o webp.o accept.o)
OPTIONS_LDFLAGS += -lbrotlienc -lzstd -lwebpmux -lwebp -ljpeg -lpng -lgif
