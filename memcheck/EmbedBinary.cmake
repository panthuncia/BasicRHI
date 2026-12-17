# cmake -DINPUT=<file> -DOUTPUT=<header> -DNAME=<symbol> -P EmbedBinary.cmake
# Writes <header> with the bytes of <file> as `inline constexpr unsigned char NAME[]`.
file(READ "${INPUT}" _hex HEX)
string(LENGTH "${_hex}" _length)
math(EXPR _bytes "${_length} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _array "${_hex}")
string(REGEX REPLACE "((0x[0-9a-f][0-9a-f],){32})" "\\1\n" _array "${_array}")
file(WRITE "${OUTPUT}" "#pragma once\n// Generated from ${INPUT}.\ninline constexpr unsigned char ${NAME}[${_bytes}] = {\n${_array}\n};\n")
