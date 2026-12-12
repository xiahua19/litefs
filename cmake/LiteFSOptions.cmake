# Shared compiler configuration for every litefs target.

set(LITEFS_WARNING_FLAGS -Wall -Wextra -Wpedantic -Wshadow -Wconversion
                         -Wnon-virtual-dtor -Wold-style-cast -Woverloaded-virtual
                         -Wdouble-promotion -Wformat=2)

if(LITEFS_WARNINGS_AS_ERRORS)
  list(APPEND LITEFS_WARNING_FLAGS -Werror)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  list(APPEND LITEFS_WARNING_FLAGS -Wimplicit-fallthrough)
endif()

find_program(LITEFS_CLANG_TIDY_EXECUTABLE NAMES clang-tidy)
# Extra flags for clang-tidy itself, e.g. the -isystem arguments a clang build
# needs when the libstdc++ headers of a non-standard GCC triple are not found
# automatically.
set(LITEFS_CLANG_TIDY_EXTRA_ARGS "" CACHE STRING "Extra arguments passed to clang-tidy")
if(LITEFS_CLANG_TIDY AND LITEFS_CLANG_TIDY_EXECUTABLE)
  set(LITEFS_CLANG_TIDY_COMMAND
      "${LITEFS_CLANG_TIDY_EXECUTABLE};-p;${CMAKE_BINARY_DIR};${LITEFS_CLANG_TIDY_EXTRA_ARGS}")
else()
  set(LITEFS_CLANG_TIDY_COMMAND "")
endif()
