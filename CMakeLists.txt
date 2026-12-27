cmake_minimum_required(VERSION 3.20)
project(xe LANGUAGES CXX C)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Developed against LLVM 21; other versions may need small API changes.
find_package(LLVM REQUIRED CONFIG)
if(NOT LLVM_VERSION_MAJOR EQUAL 21)
  message(WARNING "xec is tested with LLVM 21, not ${LLVM_PACKAGE_VERSION}")
endif()
message(STATUS "LLVM ${LLVM_PACKAGE_VERSION} in ${LLVM_DIR}")

add_executable(xec src/main.cpp src/Lexer.cpp src/Preprocessor.cpp
               src/Types.cpp src/Parser.cpp src/CodeGen.cpp src/Debug.cpp)
target_include_directories(xec SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
separate_arguments(LLVM_DEFS NATIVE_COMMAND ${LLVM_DEFINITIONS})
target_compile_definitions(xec PRIVATE ${LLVM_DEFS})
target_compile_options(xec PRIVATE -Wall -Wextra)
if(NOT LLVM_ENABLE_RTTI)
  target_compile_options(xec PRIVATE -fno-rtti)
endif()
if(LLVM_LINK_LLVM_DYLIB)
  target_link_libraries(xec PRIVATE LLVM)
else()
  llvm_map_components_to_libnames(LLVM_LIBS core orcjit native passes)
  target_link_libraries(xec PRIVATE ${LLVM_LIBS})
endif()
install(TARGETS xec)

enable_testing()
file(GLOB XE_TESTS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/ok/*.xe
     ${CMAKE_SOURCE_DIR}/tests/bad/*.xe
     ${CMAKE_SOURCE_DIR}/examples/*.xe)
foreach(file ${XE_TESTS})
  file(RELATIVE_PATH name ${CMAKE_SOURCE_DIR} ${file})
  add_test(NAME ${name}
           COMMAND ${CMAKE_SOURCE_DIR}/tests/run.sh $<TARGET_FILE:xec> ${file})
endforeach()
