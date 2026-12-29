# 独立演示工程，在仓库根目录执行 cmake -S src/ui -B build/demo
cmake_minimum_required(VERSION 3.16)
project(pottery_ui_demo LANGUAGES CXX)
find_package(Qt6 REQUIRED COMPONENTS Widgets)
# 将目录外源文件映射到构建目录，避免 MinGW 汇编器在对象文件名中处理中文绝对路径。
configure_file(../../tests/mock_engine.cpp mock_engine.cpp COPYONLY)
add_executable(pottery_gui WIN32
    main.cpp main_window.cpp pipeline_widget.cpp gantt_widget.cpp chart_widget.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/mock_engine.cpp
)
target_compile_features(pottery_gui PRIVATE cxx_std_17)
target_compile_definitions(pottery_gui PRIVATE POTTERY_MOCK)
target_include_directories(pottery_gui PRIVATE ../../include)
target_link_libraries(pottery_gui PRIVATE Qt6::Widgets)
