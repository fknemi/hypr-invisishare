PLUGIN_NAME := invisishare
TARGET      := $(PLUGIN_NAME).so
SRC         := src/main.cpp
CXX         ?= g++

HYPRLAND_CFLAGS := $(shell pkg-config --cflags hyprland pixman-1 libdrm)
CXXFLAGS        := -shared -fPIC -O2 -std=c++23 -fno-gnu-unique \
                   -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
                   -DWLR_USE_UNSTABLE $(HYPRLAND_CFLAGS)

.PHONY: all clean load unload reload

all: $(TARGET)

$(TARGET): $(SRC)
	@rm -f $(TARGET)
	$(CXX) $(CXXFLAGS) $(SRC) -o $(TARGET)

clean:
	rm -f $(TARGET)

load: $(TARGET)
	hyprctl plugin load "$(CURDIR)/$(TARGET)"

unload:
	-hyprctl plugin unload "$(CURDIR)/$(TARGET)"

reload: $(TARGET)
	-hyprctl plugin unload "$(CURDIR)/$(TARGET)"
	hyprctl plugin load "$(CURDIR)/$(TARGET)"
