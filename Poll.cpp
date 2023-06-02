#include "Poll.hpp"
#include <sys/epoll.h>
#include <cerrno>
#include <algorithm>

struct PollItem {
    int fd;
    chrono::steady_clock::time_point deadline;
    PollItem* next = nullptr;
};

PollItem* closestDeadline(PollItem* list) {
    if (list == nullptr)
        return nullptr;

    auto* cur = list;
    auto closest = cur;
    while (cur->next != nullptr) {
        cur = cur->next;
        
        if (cur->deadline < closest->deadline)
            closest = cur;
    }

    return cur;
}

int deadlineToMillis(PollItem* closest) {
    if (closest == nullptr)
        return -1;

    auto duration = closest->deadline - chrono::steady_clock::now();
    auto millis = chrono::ceil<chrono::milliseconds>(duration);

    return std::max((int)millis.count(), 0);
}

Poll::Poll(int fd) {
    efd = epoll_create(1);
    items = nullptr;
    server = fd;

    epoll_event registration = {
        EPOLLHUP | EPOLLIN,
        nullptr
    };

    if (epoll_ctl(efd, EPOLL_CTL_ADD, fd, &registration) != 0)
        throw errno;
}

void Poll::add(int fd, chrono::steady_clock::time_point deadline) {
    PollItem* newItem = new PollItem{ fd, deadline };
    epoll_event registration = {
        EPOLLHUP | EPOLLIN | EPOLLET,
        newItem
    };
    
    registration.data.ptr = newItem;

    if (epoll_ctl(efd, EPOLL_CTL_ADD, fd, &registration) != 0) {
        delete newItem;
        throw errno;
    }

    if (items == nullptr)
        items = newItem;
    else {
        PollItem* cur = items;
        while (cur->next != nullptr)
            cur = cur->next;

        cur->next = newItem;
    }
}

void Poll::remove(int fd) {
    if (fd != server) {
        if (items->fd == fd) {
            PollItem* temp = items;
            items = items->next;

            delete temp;
        } else {
            PollItem* cur = items;
            while (cur->next != nullptr && cur->next->fd != fd)
                cur = cur->next;

            if (cur->next != nullptr) {
                PollItem* temp = cur->next;
                cur->next = temp->next;

                delete temp;
            }
        }
    }

    if (epoll_ctl(efd, EPOLL_CTL_DEL, fd, nullptr) != 0)
        throw errno;
}

Result Poll::wait() {
    PollItem* closest = closestDeadline(items);
    int timeout = deadlineToMillis(closest);

    epoll_event received;
    int ret = epoll_wait(efd, &received, 1, timeout);

    if (ret == -1)
        throw errno;

    if (ret == 0)
        return Result { // Simulate close for timeout
            closest->fd,
            Result::CLOSE
        };
    else {
        auto* triggered = (PollItem*)received.data.ptr;

        int fd = triggered != nullptr ? triggered->fd : server;
        
        return Result {
            fd,
            received.events & EPOLLIN != 0 ? Result::READ : Result::CLOSE
        };
    }
}

bool Poll::empty() {
    return items == nullptr;
}
