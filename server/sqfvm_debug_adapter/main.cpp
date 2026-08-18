#include "debug_adapter.hpp"

#include <cstdio>
#include <iostream>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

int main() {
#ifdef _WIN32
    // DAP Content-Length counts exact bytes. CRT text mode would translate the
    // explicitly emitted CRLF delimiters and corrupt protocol framing.
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    sqfvm::dap::debug_adapter adapter(std::cin, std::cout);
    return adapter.run();
}
