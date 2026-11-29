.RECIPEPREFIX := >


SRCDIR  := ../../src
LIBPH8  := $(SRCDIR)/libph8.a
OBJDIR  := .
TARGET  := httpd

CC      := gcc
OPT     := -O2

# Every .c file in this directory is a part of httpd
SOURCES := $(wildcard *.c)
OBJECTS := $(SOURCES:%.c=$(OBJDIR)/%.o)
DEPS    := $(OBJECTS:.o=.d)


CPPFLAGS := -DPH7_ENABLE_THREADS=0 -DPH7_ENABLE_MATH_FUNC=1 -I$(SRCDIR) -I$(SRCDIR)/cygwin -I$(SRCDIR)/httpd
CFLAGS   := -Wall -Wextra $(OPT) -MMD -MP

LDFLAGS  :=
LDLIBS   := -lm

.PHONY: all lib clean distclean

all: $(TARGET)

$(TARGET): $(OBJECTS) $(LIBPH8)
>$(CC) $(LDFLAGS) $(OBJECTS) $(LIBPH8) $(LDLIBS) -o $@

$(OBJDIR)/%.o: %.c | $(OBJDIR)
>$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(LIBPH8):
>$(MAKE) -C $(SRCDIR)

lib:
>$(MAKE) -C $(SRCDIR)

$(OBJDIR):
>mkdir -p $@

clean:
>rm -f $(OBJECTS) $(DEPS) $(TARGET) $(TARGET).exe

distclean: clean
>$(MAKE) -C $(SRCDIR) clean

-include $(DEPS)
