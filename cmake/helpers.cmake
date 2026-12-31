#set_property(GLOBAL PROPERTY USE_FOLDERS ON)
set(GTL_IDE_FOLDER phmap)

# -------------------------------------------------------------
function(gtl_set_target_options my_target)
  target_compile_options(${my_target} PRIVATE
    $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>>:-pedantic -Wall -Wextra -Wcast-align -Wcast-qual -Wdisabled-optimization -Winit-self -Wmissing-include-dirs -Woverloaded-virtual -Wredundant-decls -Wshadow -Wswitch-default -Wunused -Wno-gnu-zero-variadic-macro-arguments>
    $<$<CXX_COMPILER_ID:GNU>:-pedantic -Wall -Wextra -Wcast-align -Wcast-qual -Wdisabled-optimization -Winit-self -Wmissing-include-dirs -Woverloaded-virtual -Wredundant-decls -Wshadow -Wswitch-default -Wunused -Wno-interference-size>
    $<$<CXX_COMPILER_ID:MSVC>:/W4 /Zc:__cplusplus /bigobj>
  )

  if (GTL_SANITIZE)
    set(clang_san_options -g -fsanitize=undefined -fno-sanitize-recover=all -fsanitize=float-divide-by-zero
                             -fsanitize=float-cast-overflow -fno-sanitize=null -fno-sanitize=alignment -fPIE
                             -fno-omit-frame-pointer )
    target_compile_options(${my_target} PUBLIC ${clang_san_options} )
    target_link_options(${my_target} PUBLIC ${clang_san_options} )
  endif()
endfunction()

# -------------------------------------------------------------
function(gtl_cc_app my_target)
  cmake_parse_arguments(GTL_CC_APP
    ""
    ""
    "SRCS;LIBS"
    ${ARGN}
  )
  add_executable(${my_target} ${GTL_CC_APP_SRCS} ${natvis})
  target_link_libraries(${my_target} PRIVATE ${PROJECT_NAME} ${GTL_CC_APP_LIBS})
  gtl_set_target_options(${my_target})
endfunction()

# -------------------------------------------------------------
# gtl_cc_test(NAME awesome_test
#             SRCS "awesome_test.cpp"
#             DEPS phmap::awesome gmock gtest_main
#             [SHARDS n])
#
# SHARDS n registers the executable as n ctest tests, each running
# one googletest shard (GTEST_TOTAL_SHARDS/GTEST_SHARD_INDEX), so
# that `ctest -j` can run them in parallel. Use it for executables
# which take much longer than the others. googletest assigns test
# cases to shards round-robin, in declaration order.
# -------------------------------------------------------------
function(gtl_cc_test)
  cmake_parse_arguments(GTL_CC_TEST
    ""
    "NAME;SHARDS"
    "SRCS;DEPS"
    ${ARGN}
  )

  set(_NAME "test_${GTL_CC_TEST_NAME}")
  add_executable(${_NAME} ${GTL_CC_TEST_SRCS} ${natvis})
  target_link_libraries(${_NAME} PRIVATE ${PROJECT_NAME} ${GTL_CC_TEST_DEPS})
  gtl_set_target_options(${_NAME})

  # Add all Abseil targets to a a folder in the IDE for organization.
  set_property(TARGET ${_NAME} PROPERTY FOLDER ${GTL_IDE_FOLDER}/test)

  if (GTL_CC_TEST_SHARDS GREATER 1)
    math(EXPR _last "${GTL_CC_TEST_SHARDS} - 1")
    foreach(_shard RANGE ${_last})
      add_test(NAME ${_NAME}.${_shard} COMMAND ${_NAME})
      set_tests_properties(${_NAME}.${_shard} PROPERTIES ENVIRONMENT
        "GTEST_TOTAL_SHARDS=${GTL_CC_TEST_SHARDS};GTEST_SHARD_INDEX=${_shard}")
    endforeach()
  else()
    add_test(NAME ${_NAME} COMMAND ${_NAME})
  endif()
endfunction()

# -------------------------------------------------------------
function(gtl_check_target my_target)
  if(NOT TARGET ${my_target})
    message(FATAL_ERROR " GTL: compiling phmap tests requires a ${my_target} CMake target in your project,
                   see CMake/README.md for more details")
  endif(NOT TARGET ${my_target})
endfunction()
