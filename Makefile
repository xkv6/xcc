include config.mk

SRC:=xcc.c\
     mem.c\
     lexer.c

OBJ:=$(SRC:.c=.o)

all: $(OBJ)
	$(CC) $(LIBS) $(OBJ) -o xcc

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

.PHONY: clean
clean:
	@rm -rfv $(OBJ) xcc
