CC = gcc

CFLAGS = $(shell pkg-config --cflags gtk+-3.0 vte-2.91 gstreamer-1.0 gstreamer-pbutils-1.0)

LIBS = $(shell pkg-config --libs gtk+-3.0 vte-2.91 gstreamer-1.0 gstreamer-pbutils-1.0) -lm

TARGET = terminal

SOURCES = terminal.c globe.c

all: $(TARGET)

$(TARGET): $(SOURCES)
	$(CC) $(CFLAGS) $(SOURCES) -o $(TARGET) $(LIBS)

run: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET)
