# Stands in for CMake's own FindOpenSSL in the macOS build.
#
# On every host but Windows, xboxrecomp's kernel library asks for OpenSSL and
# links OpenSSL::Crypto. Nothing in it calls OpenSSL: its SHA-1, RC4 and HMAC
# are its own code. An empty target keeps that request satisfied, so a Mac
# needs no OpenSSL to build or to run the game. If a later toolkit does start
# calling it, the link stops on the missing symbols.
if(NOT TARGET OpenSSL::Crypto)
    add_library(OpenSSL::Crypto INTERFACE IMPORTED GLOBAL)
endif()
set(OpenSSL_FOUND TRUE)
set(OPENSSL_FOUND TRUE)
