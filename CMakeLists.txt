cmake_minimum_required(VERSION 3.16)
project(pottery_os LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 显式开关：核心开发人员默认 OFF（无需安装 Qt），界面开发和联调时显式设为 ON
option(BUILD_GUI "Build Qt GUI application" OFF)
# 左恒健离线开发 UI 时可开启 USE_MOCK_FOR_GUI=ON，使用 tests/mock_engine.cpp 替代核心引擎
option(USE_MOCK_FOR_GUI "Link GUI against mock engine for offline UI development" OFF)

if(MSVC)
    add_compile_options(/utf-8 /W3)
else()
    add_compile_options(-Wall -Wextra)
endif()

# ---------------- 核心静态库（严禁依赖 Qt） ----------------
add_library(pottery_core STATIC
    src/core/event_recorder.cpp
    src/core/engine_win_sem.cpp
    src/core/engine_and_sem.cpp
    src/core/engine_monitor.cpp
    src/core/engine_lockfree.cpp
    src/core/engine_factory.cpp
    src/core/scheduler.cpp
    src/core/storage.cpp
)

target_include_directories(pottery_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
)

# ---------------- 刘阳：实验命令行运行器 ----------------
add_executable(pottery_exp
    src/core/experiment_runner.cpp
)
target_link_libraries(pottery_exp PRIVATE pottery_core)

# ---------------- 四人独立自测程序 ----------------
add_executable(test_scheduler_exp tests/test_scheduler_exp.cpp)
target_link_libraries(test_scheduler_exp PRIVATE pottery_core)

add_executable(test_sem_engines tests/test_sem_engines.cpp)
target_link_libraries(test_sem_engines PRIVATE pottery_core)

add_executable(test_monitor_lockfree tests/test_monitor_lockfree.cpp)
target_link_libraries(test_monitor_lockfree PRIVATE pottery_core)

# ---------------- 左恒健：Qt 图形界面（需显式 -DBUILD_GUI=ON） ----------------
if(BUILD_GUI)
    set(CMAKE_AUTOMOC ON)
    set(CMAKE_AUTORCC ON)
    set(CMAKE_AUTOUIC ON)

    find_package(Qt6 REQUIRED COMPONENTS Widgets Charts)

    file(GLOB UI_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/*.h"
    )

    if(USE_MOCK_FOR_GUI)
        add_executable(pottery_gui
            ${UI_SOURCES}
            tests/mock_engine.cpp
            src/core/event_recorder.cpp
            src/core/storage.cpp
        )
        target_include_directories(pottery_gui PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party
        )
    else()
        add_executable(pottery_gui ${UI_SOURCES})
        target_link_libraries(pottery_gui PRIVATE pottery_core)
    endif()

    target_link_libraries(pottery_gui PRIVATE Qt6::Widgets Qt6::Charts)
endif()
