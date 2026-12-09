# merge_archive.cmake - generic .a merge tool
# Usage: cmake -DALXLIB_ARCHIVE=output.a -DTHIRD_PARTY_LIBS_FILE=list.txt -DAR=/usr/bin/ar -P merge_archive.cmake

cmake_minimum_required(VERSION 3.16)

# Read the list of .a files to merge from a file
if(THIRD_PARTY_LIBS_FILE)
    file(READ ${THIRD_PARTY_LIBS_FILE} CONTENT)
    string(REGEX REPLACE "\n" ";" ARCHIVE_LIST "${CONTENT}")
endif()

# Temporary directory (next to the output file)
get_filename_component(OUTPUT_DIR ${ALXLIB_ARCHIVE} DIRECTORY)
get_filename_component(OUTPUT_NAME ${ALXLIB_ARCHIVE} NAME_WE)
set(MERGE_DIR ${OUTPUT_DIR}/merge_${OUTPUT_NAME}_tmp)
execute_process(COMMAND rm -rf ${MERGE_DIR})
file(MAKE_DIRECTORY ${MERGE_DIR})

# Duplicate member names across archives (lz4 and zstd both carry xxhash.o) get the archive stem
# as a prefix instead of overwriting each other.
file(MAKE_DIRECTORY ${MERGE_DIR}/_extract)
foreach(ARCHIVE ${ARCHIVE_LIST})
    if(EXISTS ${ARCHIVE})
        get_filename_component(ARCHIVE_STEM ${ARCHIVE} NAME_WE)
        set(EXTRACT_DIR ${MERGE_DIR}/_extract/${ARCHIVE_STEM})
        file(MAKE_DIRECTORY ${EXTRACT_DIR})
        execute_process(
            COMMAND ${AR} x ${ARCHIVE}
            WORKING_DIRECTORY ${EXTRACT_DIR}
            RESULT_VARIABLE RET
        )
        file(GLOB ARCHIVE_OBJECTS "${EXTRACT_DIR}/*.o")
        foreach(OBJ ${ARCHIVE_OBJECTS})
            get_filename_component(OBJ_NAME ${OBJ} NAME)
            set(TARGET_OBJ ${MERGE_DIR}/${OBJ_NAME})
            if(EXISTS ${TARGET_OBJ})
                set(TARGET_OBJ ${MERGE_DIR}/${ARCHIVE_STEM}_${OBJ_NAME})
                set(SUFFIX 1)
                while(EXISTS ${TARGET_OBJ})
                    set(TARGET_OBJ ${MERGE_DIR}/${ARCHIVE_STEM}_${SUFFIX}_${OBJ_NAME})
                    math(EXPR SUFFIX "${SUFFIX} + 1")
                endwhile()
            endif()
            execute_process(COMMAND ${CMAKE_COMMAND} -E copy ${OBJ} ${TARGET_OBJ})
        endforeach()
    endif()
endforeach()

# Append to the target .a (existing content is kept)
file(GLOB ALL_OBJECTS "${MERGE_DIR}/*.o")
if(ALL_OBJECTS)
    execute_process(
        COMMAND ${AR} rcs ${ALXLIB_ARCHIVE} ${ALL_OBJECTS}
        WORKING_DIRECTORY ${MERGE_DIR}
        RESULT_VARIABLE RET
    )
endif()

# Clean up the temporary directory
execute_process(COMMAND rm -rf ${MERGE_DIR})
