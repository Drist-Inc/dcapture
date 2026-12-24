# Linux containers can reject TSan's attempt to disable ASLR for an incompatible
# mapping. Only retry this pre-main CHECK with a fresh randomized layout.
set(startup_check "^ThreadSanitizer: CHECK failed: tsan_platform_linux[.]cpp:[0-9]+ [^\r\n]*personality[(]old_personality [|] ADDR_NO_RANDOMIZE[)][^\r\n]*$")
set(attempt 0)
while(attempt LESS 128)
    math(EXPR attempt "${attempt} + 1")
    execute_process(COMMAND "${TEST_PROGRAM}" RESULT_VARIABLE result
        OUTPUT_VARIABLE output ERROR_VARIABLE output
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_STRIP_TRAILING_WHITESPACE)
    if(result STREQUAL "0" OR NOT output MATCHES "${startup_check}")
        break()
    endif()
endwhile()

if(attempt GREATER 1)
    message(STATUS "ThreadSanitizer startup attempts: ${attempt}")
endif()
if(NOT output STREQUAL "")
    message("${output}")
endif()
if(NOT result STREQUAL "0")
    message(FATAL_ERROR "${TEST_PROGRAM} failed (${result})")
endif()
