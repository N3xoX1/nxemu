cmake_policy(VERSION 3.22)

file(GLOB_RECURSE sources "${MODULE_DIR}/*.cpp" "${MODULE_DIR}/*.h")
list(REMOVE_ITEM sources "${MODULE_DIR}/version.h")

set(changed_sources "")
foreach(source IN LISTS sources)
    if("${source}" IS_NEWER_THAN "${STAMP}" OR "${RULES}" IS_NEWER_THAN "${STAMP}")
        list(APPEND changed_sources "${source}")
    endif()
endforeach()

if(changed_sources)
    set(source_list "${STAMP}.sources")
    list(JOIN changed_sources "\n" source_lines)
    file(WRITE "${source_list}" "${source_lines}")
    execute_process(COMMAND "${CLANG_FORMAT}" --dry-run -Werror "--files=${source_list}" RESULT_VARIABLE result OUTPUT_QUIET)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "The files above do not match src/.clang-format. Fix them with ${CLANG_FORMAT} -i <file>")
    endif()
endif()

file(TOUCH "${STAMP}")
