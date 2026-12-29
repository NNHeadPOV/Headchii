# SPDX-License-Identifier: GPL-3.0-only

file(GLOB translator CONFIGURE_DEPENDS
    third_party/dxbc/src/dxbc/*.cpp
    third_party/dxbc/src/spirv/*.cpp
    third_party/dxbc/src/util/*.cpp)
add_library(lsfg4 STATIC src/session.cpp ${translator})
add_library(LSFG4::Vulkan ALIAS lsfg4)
target_include_directories(lsfg4 PUBLIC include PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_include_directories(lsfg4 SYSTEM PUBLIC
    third_party/picosha2
    third_party/dxbc/include/dxbc
    third_party/dxbc/include/spirv
    third_party/dxbc/include/util
    third_party/dxbc/include/dxvk)
target_link_libraries(lsfg4 PUBLIC Vulkan::Headers)
set_target_properties(lsfg4 PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    LICHII_NOTICES "LICENSE;NOTICE.md;README.md;third_party/dxbc/LICENSE.md;third_party/dxbc/Khronos.txt;third_party/picosha2/LICENSE")
if (MSVC)
    target_compile_options(lsfg4 PRIVATE /bigobj /permissive-)
    target_compile_definitions(lsfg4 PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()

if (LICHII_TESTS)
    add_executable(lsfg4_tests tests/plan.cpp)
    target_include_directories(lsfg4_tests PRIVATE src)
    target_link_libraries(lsfg4_tests PRIVATE LSFG4::Vulkan)
    set_target_properties(lsfg4_tests PROPERTIES EXCLUDE_FROM_ALL OFF)
    add_test(NAME lsfg4_plan COMMAND lsfg4_tests)
endif()
