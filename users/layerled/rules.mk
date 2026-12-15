SRC += layer_lighting.c layerled.c

# Live-configurable LCD layouts for boards with the Mechboards display.
ifeq ($(strip $(LAYERLED_SCREENS)), yes)
    SRC += screens.c
    OPT_DEFS += -DLAYERLED_SCREENS_ENABLE
endif
