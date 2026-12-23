cmake_minimum_required(VERSION 3.25)
project(WideConsumer LANGUAGES CXX)

find_package(Wide 1 CONFIG REQUIRED)

add_executable(wide_example main.cpp)
target_link_libraries(wide_example PRIVATE Wide::core)
