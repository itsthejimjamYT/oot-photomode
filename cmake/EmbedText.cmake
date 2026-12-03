# cmake -DSRC=<text file> -DDST=<header> -DNAME=<C identifier> -P EmbedText.cmake
# Writes the file as a NUL-terminated char array (no string-literal length limit), e.g. GLSL compiled by the driver.
file(READ "${SRC}" hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
string(REGEX REPLACE "(0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,)" "\\1\n" bytes "${bytes}")
file(WRITE "${DST}.tmp" "// generated from ${SRC} by cmake/EmbedText.cmake\n#pragma once\nstatic const char ${NAME}[] = {\n${bytes}0x00 };\n")
file(COPY_FILE "${DST}.tmp" "${DST}" ONLY_IF_DIFFERENT)
file(REMOVE "${DST}.tmp")
