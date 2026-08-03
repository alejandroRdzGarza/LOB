cmake_minimum_required(VERSION 3.16)
project(lob_matching_engine CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Default to a release build. Benchmarking a debug build measures nothing useful:
# without optimisation the compiler leaves every inlinable call as a real call,
# which buries the difference we are trying to see.
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# -O3 for the benchmark. -DNDEBUG strips the asserts in the pool allocator so
# they are not part of the measured code.
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")

add_library(order_book
    src/order_book_v1.cpp
    src/order_book_v2.cpp
)
target_include_directories(order_book PUBLIC include)

add_executable(lob_benchmark benchmark/main.cpp)
target_link_libraries(lob_benchmark PRIVATE order_book)
