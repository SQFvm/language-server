#include "main.hpp"
#include "language_server.hpp"
#include <cstdio>
#include <iostream>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

using namespace std;


int main(int argc, char **argv)
{
#ifdef _WIN32
    // JSON-RPC is byte framed. Prevent CRT text-mode translation on the
    // protocol streams so Content-Length remains an exact byte count.
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
#ifdef _DEBUG
    _CrtDbgReport(_CRT_ASSERT, "", 0, "", "Waiting for debugger.");
    if (std::filesystem::exists("replay.rpc.json"))
    {
        auto file = std::ifstream("replay.rpc.json");
        sqfvm::language_server::language_server lssqf(jsonrpc(file, std::cout, jsonrpc::detach, jsonrpc::skip));
        lssqf.listen();
    }
    else {
#endif // _DEBUG
        sqfvm::language_server::language_server lssqf;
        lssqf.listen();
#ifdef _DEBUG
    }
#endif // _DEBUG
    return 0;
}
