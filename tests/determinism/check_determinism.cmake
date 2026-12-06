# Runs baker_determinism in two layouts, each its own process, and compares the transcripts
# byte for byte. Each run already compares its own two passes.
#   -DEXE=<baker_determinism> -DOUT=<directory for the transcripts>
foreach(layout plain scrambled)
  execute_process(COMMAND ${EXE} ${layout} ${OUT}/determinism_${layout}.txt
                  RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE errors)
  message(STATUS "${output}")
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "baker_determinism ${layout} failed (${result}):\n${output}${errors}")
  endif()
endforeach()
execute_process(COMMAND ${CMAKE_COMMAND} -E compare_files ${OUT}/determinism_plain.txt
                        ${OUT}/determinism_scrambled.txt RESULT_VARIABLE differ)
if(NOT differ EQUAL 0)
  message(FATAL_ERROR "the plain and scrambled transcripts differ: compare "
                      "${OUT}/determinism_plain.txt and ${OUT}/determinism_scrambled.txt")
endif()
