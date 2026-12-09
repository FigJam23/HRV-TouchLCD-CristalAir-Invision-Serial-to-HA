SET(SOURCES ui_comp_power.c
    ui_comp.c
    ui_Home_Screen.c
    ui_Menu_Screen.c
    ui_Info_Screen.c
    ui_Help_Screen.c
    ui.c
    ui_comp_hook.c
    ui_helpers.c
    ui_img_touchscreen_bg_240x320_16bit_rounded_png.c
    ui_img_cold_icon_48x48_small_png.c
    ui_img_sun_icon_48x48_png.c
    ui_img_air_down_cold_48x48_small_png.c
    ui_img_air_down_warm_48x48_small_png.c
    ui_img_menu16bit_png.c)

add_library(ui ${SOURCES})
