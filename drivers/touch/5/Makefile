ifeq ($(BOARD_MODEL),walnutpi-1b)
obj-m +=  ads7846.o
else ifeq ($(BOARD_MODEL),walnutpi-2b)
obj-y +=  gt9xx/
obj-m +=  wpi-gt9xx-mouse-drv.o
obj-m +=  wpi-jd9366-touch.o
obj-m +=  wpi-jd9366-mouse-drv.o
obj-m +=  ads7846.o
obj-m +=  rpi-ft5x06.o
obj-m +=  ili210x_mouse_drv.o
else ifeq ($(BOARD_MODEL),cybercam)
# cybercam 在 kernel 5 下不需要触摸驱动
else
# 未知板子，全量编译
obj-y +=  gt9xx/
obj-m +=  wpi-gt9xx-mouse-drv.o
obj-m +=  wpi-jd9366-touch.o
obj-m +=  wpi-jd9366-mouse-drv.o
obj-m +=  ads7846.o
obj-m +=  rpi-ft5x06.o
endif

# 各鼠标驱动把公共手势层一起编进自己的模块（搬走单个驱动时带走 touch_mouse.c/.h 即可）
wpi-gt9xx-mouse-drv-y := wpi-gt9xx-mouse.o touch_mouse.o
ili210x_mouse_drv-y := ili210x_mouse.o touch_mouse.o
wpi-jd9366-mouse-drv-y := wpi-jd9366-mouse.o touch_mouse.o
