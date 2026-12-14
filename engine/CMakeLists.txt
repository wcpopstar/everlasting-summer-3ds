cmake_minimum_required(VERSION 3.13)
project(es3ds C)

set(CMAKE_C_STANDARD 11)

add_executable(es3ds
    source/main.c
    source/script.c
    source/scene.c
    source/audio.c
    source/cards.c
    source/movie.c
    source/gui.c
    source/gallery.c
)
target_compile_options(es3ds PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
target_include_directories(es3ds PRIVATE ${DEVKITPRO}/portlibs/3ds/include)
target_link_directories(es3ds PRIVATE ${DEVKITPRO}/portlibs/3ds/lib)
target_link_libraries(es3ds PRIVATE citro2d citro3d vorbisidec ogg ctru m)

# icon.png is a local (non-redistributable) icon; the public repo ships icon_fan.png
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/icon.png)
    set(ES_ICON ${CMAKE_CURRENT_SOURCE_DIR}/icon.png)
else()
    set(ES_ICON ${CMAKE_CURRENT_SOURCE_DIR}/icon_fan.png)
endif()

ctr_generate_smdh(es3ds.smdh
    NAME        "Бесконечное лето"
    DESCRIPTION "Everlasting Summer — порт для 3DS"
    AUTHOR      "фанатский порт"
    ICON        ${ES_ICON}
)
# no romfs: fonts and interface art come from the game, so the installer puts them on the SD card
ctr_create_3dsx(es3ds SMDH es3ds.smdh)
