cmake_minimum_required(VERSION 3.20)
project(ae3_achievements LANGUAGES C CXX)

set(RL_ACH_ROOT "" CACHE PATH "Local checkout of RecompAchievements")
add_subdirectory("${RL_ACH_ROOT}/sdk" sdk EXCLUDE_FROM_ALL)
# cJSON defaults to DLL exports on Windows. The game links it statically.
target_compile_definitions(rl_achievements PRIVATE CJSON_HIDE_SYMBOLS)
add_library(ae3_achievements STATIC ae3_achievements.cpp)
target_compile_features(ae3_achievements PUBLIC cxx_std_20)
target_include_directories(ae3_achievements PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(ae3_achievements PRIVATE rl_achievements)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test_snapshot.cpp")
    add_executable(test_snapshot test_snapshot.cpp)
    target_compile_features(test_snapshot PRIVATE cxx_std_20)
    target_link_libraries(test_snapshot PRIVATE rl_achievements)
endif()
