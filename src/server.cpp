#include "server.hpp"

#include "command_handler.hpp"
#include "resp.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

Server::Server(int port)
    : port_(port), server_fd_(-1) {
}

void Server::start() {
    server_fd_ = socket(AF_INET, SOCK_STREAM, 0);

    if (server_fd_ < 0) {
        std::cerr << "Failed to create server socket\n";
        return;
    }

    int reuse = 1;

    if (setsockopt(
            server_fd_,
            SOL_SOCKET,
            SO_REUSEADDR,
            &reuse,
            sizeof(reuse)
        ) < 0) {

        std::cerr << "setsockopt failed: "
                  << std::strerror(errno) << "\n";

        close(server_fd_);
        return;
    }

    sockaddr_in server_addr{};

    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(port_);

    if (::bind(
            server_fd_,
            reinterpret_cast<sockaddr*>(&server_addr),
            sizeof(server_addr)
        ) != 0) {

        std::cerr << "Failed to bind to port "
                  << port_ << "\n";

        close(server_fd_);
        return;
    }

    constexpr int connection_backlog = 5;

    if (listen(server_fd_, connection_backlog) != 0) {
        std::cerr << "listen failed\n";

        close(server_fd_);
        return;
    }

    std::cout << "Redis server listening on port "
              << port_ << "\n";

    while (true) {
        sockaddr_in client_addr{};
        socklen_t client_addr_len = sizeof(client_addr);

        int client_fd = accept(
            server_fd_,
            reinterpret_cast<sockaddr*>(&client_addr),
            &client_addr_len
        );

        if (client_fd < 0) {
            if (errno == EINTR) {
                continue;
            }

            std::cerr << "Failed to accept client: "
                      << std::strerror(errno) << "\n";

            continue;
        }

        std::cout << "Client connected\n";

        std::thread client_thread(
            &Server::handle_client,
            this,
            client_fd
        );

        client_thread.detach();
    }

    close(server_fd_);
}

void Server::handle_client(int client_fd) {
    char chunk[4096];

    // TCP is a byte stream. A command may arrive in multiple reads,
    // or multiple commands may arrive in one read.
    std::string buffer;

    while (true) {
        ssize_t n = recv(
            client_fd,
            chunk,
            sizeof(chunk),
            0
        );

        if (n <= 0) {
            break;
        }

        buffer.append(chunk, static_cast<size_t>(n));

        // Process all complete commands in the buffer.
        while (true) {
            auto result = resp::parse_command(buffer);

            if (result.status == resp::ParseStatus::Incomplete) {
                break;
            }

            if (result.status == resp::ParseStatus::Error) {
                std::string error = resp::error("ERR protocol error");

                send(
                    client_fd,
                    error.data(),
                    error.size(),
                    0
                );

                close(client_fd);
                return;
            }

            std::string reply =
                command_handler::execute(result.args);

            // Send the response. Handle partial writes.
            size_t sent = 0;

            while (sent < reply.size()) {
                ssize_t written = send(
                    client_fd,
                    reply.data() + sent,
                    reply.size() - sent,
                    0
                );

                if (written <= 0) {
                    close(client_fd);
                    return;
                }

                sent += static_cast<size_t>(written);
            }

            buffer.erase(0, result.consumed);
        }
    }

    close(client_fd);
}