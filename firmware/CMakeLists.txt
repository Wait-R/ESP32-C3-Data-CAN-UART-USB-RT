# ESP32-C3 数据收发器
cmake_minimum_required(VERSION 3.16)

# 直接在这里钉住目标芯片，省得每次手动 idf.py set-target
set(IDF_TARGET "esp32c3")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32c3_dataradio)
