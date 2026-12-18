CC      := gcc
CFLAGS  := -Wall -Wextra -g -O2 -Ithird_party
LDFLAGS := -lm

SRC     := src/stage1_v4l2/main.c src/stage1_v4l2/camera.c
TARGET  := camera_app

.PHONY: all clean run

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

run: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET)
