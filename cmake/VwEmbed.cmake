# cmake -DINPUT=<file> -DOUTPUT=<header> -DNAME=<symbol> -P VwEmbed.cmake
#
# Writes a header defining `NAME`, an array holding the bytes of INPUT, and
# NAME_size.
file(READ "${INPUT}" hex HEX)
string(LENGTH "${hex}" length)
math(EXPR size "${length} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
file(WRITE "${OUTPUT}" "#pragma once\n\nalignas(4) inline constexpr unsigned char ${NAME}[] = {\n  ${bytes}\n};\ninline constexpr unsigned long ${NAME}_size = ${size};\n")
