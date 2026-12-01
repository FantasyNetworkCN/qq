cmake_minimum_required(VERSION 4.3)
project(qq)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)


find_package(Qt6 COMPONENTS
        Core
        Gui
        Widgets
        REQUIRED)

add_executable(qq main.cpp)
target_link_libraries(qq
        Qt::Core
        Qt::Gui
        Qt::Widgets
)
