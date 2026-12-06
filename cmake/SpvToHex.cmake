# Portable replacement for `hexdump -ve '/4 "0x%02X, "'`: writes a SPIR-V binary as a list of
# little-endian 32-bit words, for inclusion in a C++ array initialiser.
#
#   cmake -DINPUT=<file.spv> -DOUTPUT=<file> -P SpvToHex.cmake

file(READ "${INPUT}" _hex HEX)
string(REGEX REPLACE "(..)(..)(..)(..)" "0x\\4\\3\\2\\1, " _words "${_hex}")
file(WRITE "${OUTPUT}" "${_words}")
