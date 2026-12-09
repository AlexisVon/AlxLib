# alxscpt - script engine

file(GLOB ALXSCPT_SOURCES
    ${CMAKE_SOURCE_DIR}/source/alxscpt/*.cpp
    ${CMAKE_SOURCE_DIR}/source/alxscpt/script/*.cpp
)

set(ALXSCPT_INCLUDE_DIRS
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/include/alxbase
    ${CMAKE_SOURCE_DIR}/include/alxcore
    ${CMAKE_SOURCE_DIR}/include/alxscpt
)

include(CheckCXXCompilerFlag)
check_cxx_compiler_flag(-fno-semantic-interposition ALXSCPT_HAS_NO_SEMANTIC_INTERPOSITION)

# OBJECT library (shared)
if(ALXSCPT_ENABLE)
    add_library(alxscpt_obj OBJECT ${ALXSCPT_SOURCES})
    target_include_directories(alxscpt_obj PUBLIC ${ALXSCPT_INCLUDE_DIRS})
    target_include_directories(alxscpt_obj PRIVATE ${CMAKE_SOURCE_DIR}/source/alxscpt)
    target_compile_features(alxscpt_obj PUBLIC cxx_std_17)
    set_target_properties(alxscpt_obj PROPERTIES POSITION_INDEPENDENT_CODE ON)
    if(ALXSCPT_HAS_NO_SEMANTIC_INTERPOSITION)
        target_compile_options(alxscpt_obj PRIVATE -fno-semantic-interposition)
    endif()
endif()

# OBJECT library (static): independently compiled; ALEXISLIB_STATIC=1 compiles out dlopen
if(ALXSCPT_STATIC)
    add_library(alxscpt_static_obj OBJECT ${ALXSCPT_SOURCES})
    target_include_directories(alxscpt_static_obj PUBLIC ${ALXSCPT_INCLUDE_DIRS})
    target_include_directories(alxscpt_static_obj PRIVATE ${CMAKE_SOURCE_DIR}/source/alxscpt)
    target_compile_features(alxscpt_static_obj PUBLIC cxx_std_17)
    set_target_properties(alxscpt_static_obj PROPERTIES POSITION_INDEPENDENT_CODE ON)
    if(ALXSCPT_HAS_NO_SEMANTIC_INTERPOSITION)
        target_compile_options(alxscpt_static_obj PRIVATE -fno-semantic-interposition)
    endif()
    target_compile_definitions(alxscpt_static_obj PRIVATE ALEXISLIB_STATIC=1)
endif()

# Shared library
if(ALXSCPT_ENABLE)
    add_library(alxscpt SHARED $<TARGET_OBJECTS:alxscpt_obj>)
    target_include_directories(alxscpt PUBLIC ${ALXSCPT_INCLUDE_DIRS})
    target_compile_features(alxscpt PUBLIC cxx_std_17)
    target_compile_definitions(alxscpt PRIVATE ALXSCPTLIB_EXPORTS)
    target_link_libraries(alxscpt PUBLIC alxbase alxcore)
    set_target_properties(alxscpt PROPERTIES
        OUTPUT_NAME alxscpt
        VERSION ${ALXLIB_VERSION}
        SOVERSION ${ALXLIB_SOVERSION}
    )
endif()

# Static library (scpt only; link plugins are refused in static builds)
if(ALXSCPT_STATIC)
    add_library(alxscpt_static STATIC $<TARGET_OBJECTS:alxscpt_static_obj>)
    target_include_directories(alxscpt_static PUBLIC ${ALXSCPT_INCLUDE_DIRS})
    target_compile_features(alxscpt_static PUBLIC cxx_std_17)
    target_compile_definitions(alxscpt_static INTERFACE ALEXISLIB_STATIC=1)
    set_target_properties(alxscpt_static PROPERTIES OUTPUT_NAME alxscpt)
endif()
