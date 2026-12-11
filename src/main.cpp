#include "server.hpp"

#include <iostream>

int main() {
    std::cout << std::unitbuf;
    std::cerr << std::unitbuf;

    Server server(6379);

    server.start();

    return 0;
}