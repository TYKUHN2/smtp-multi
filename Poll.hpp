#pragma once
#include <chrono>
namespace chrono = std::chrono;
using namespace std::chrono_literals;

struct PollItem;

struct Result {
    int fd;
    enum {
        READ,
        CLOSE
    } event;
};

class Poll {
    int efd;
    PollItem* items;
    int server;

public:
    Poll(int fd);

    void add(int fd, chrono::steady_clock::time_point deadline);
    void remove(int fd);

    Result wait();
    bool empty();
};
