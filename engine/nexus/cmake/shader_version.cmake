# The version of the shader compiler is what its source is: a saved shader (or a saved refusal) of another
# build is never used again. A number that somebody has to raise was forgotten for ten changes in December 2026.
# Runs with -DOUT=<header> -DDIR=<engine/nexus>.
file(GLOB files ${DIR}/gpu/shader/*.cpp ${DIR}/gpu/shader/*.h)
list(SORT files)
set(all "")
foreach(f ${files})
  file(SHA256 ${f} h)
  string(APPEND all ${h})
endforeach()
string(SHA256 sum "${all}")
string(SUBSTRING ${sum} 0 8 short)
set(text "// made by cmake/shader_version.cmake\n#define NEXUS_SHADER_SOURCE 0x${short}u\n")
if(EXISTS ${OUT})
  file(READ ${OUT} old)
endif()
if(NOT "${old}" STREQUAL "${text}")
  file(WRITE ${OUT} "${text}")
endif()
