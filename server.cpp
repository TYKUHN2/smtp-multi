#include <sys/socket.h>
#include <cstring>
#include <arpa/inet.h>
#include <sys/epoll.h>
#include "Poll.hpp"
#include <unistd.h>
#include <errno.h>
#include <sys/un.h>
#include <netdb.h>

const char ATTR_CLIENT_ADDR[] = "client_address";
const char ATTR_CLIENT_PORT[] = "client_port";
const char ATTR_SERVER_ADDR[] = "server_address";
const char ATTR_SERVER_PORT[] = "server_port";

enum BOOL_RESULT {
    FALSE,
    TRUE,
    UNKNOWN
};

struct Attr {
    const char* name = nullptr;
    char* value = nullptr;

    ~Attr() {
        delete[] value;
    }
};

// 0x16 HANDSHAKE 0x03 0x00 SSL 3.0 (Zeroed out minor for shortcutting)
const unsigned char TLS_FINGERPRINT[] = { 0x16, 0x03, 0x00 };

// 0x01 CLIENT_HELLO 0x00 because how the hell you got a bigger handshake than record?
const unsigned char HELLO_FINGERPRINT[] = { 0x01, 0x00 };

/**
 * Determines if a given socket is pregreeting or SSL handshaking.
 * 
 * We also progressively test to do early fails, especially on pregreets that may not contain enough bytes.
 * 
 * @return Not a handshake
 */
BOOL_RESULT isPregreet(int fd) {
    unsigned char header[10];
    size_t recved = recv(fd, header, sizeof(header), MSG_PEEK);
    if (recved < 3) // Minimum to do any tests
        return BOOL_RESULT::UNKNOWN;

    header[2] = 0x00; // Zero out the minor version to shortcut comparisons.

    // Quickly match first 3 bytes
    if (memcmp(header, TLS_FINGERPRINT, sizeof(TLS_FINGERPRINT)) != 0)
        return BOOL_RESULT::TRUE;

    if (recved < 7) // Minimum to continue
        return BOOL_RESULT::UNKNOWN;

    // Quickly match more of the header
    if (memcmp(header + 5, HELLO_FINGERPRINT, sizeof(HELLO_FINGERPRINT)) != 0)
        return BOOL_RESULT::TRUE;
    
    if (recved < 10) // Minimum to continue
        return BOOL_RESULT::UNKNOWN;

    // Some final sanity checks
    if (header[1] != header[9])
        return BOOL_RESULT::TRUE;

    uint16_t record_size = ntohs(*(uint16_t*)(header + 3));
    uint16_t hello_size = ntohs(*(uint16_t*)(header + 7));

    if (record_size != hello_size + 4)
        return BOOL_RESULT::TRUE;

    return BOOL_RESULT::FALSE;
}

void writeAttrs(int fd, Attr* list, int listLen) {
    int bufLen = 0;
    for (int i = 0; i < listLen; i++) {
        Attr& attr = list[i];
        bufLen += strlen(attr.name) + strlen(attr.value) + 2;
    }

    char buf[bufLen + 1];
    char* pos = buf;
    for (int i = 0; i < listLen; i++) {
        Attr& attr = list[i];

        strcpy(pos, attr.name);
        pos += strlen(attr.name) + 1;

        strcpy(pos, attr.value);
        pos += strlen(attr.value) + 1;
    }

    buf[bufLen] = 0;

    send(fd, buf, bufLen + 1, 0);
}

void sendFdToFd(int tgt, int fd) {
    msghdr hdr;

    memset(&hdr, 0, sizeof(msghdr));

    iovec iov;
    iov.iov_base = (void*)"";
    iov.iov_len = 1;

    hdr.msg_iov = &iov;
    hdr.msg_iovlen = 1;
    
    hdr.msg_name = nullptr;
    hdr.msg_namelen = 0;

    union {
        cmsghdr hdr;
        unsigned char data[CMSG_SPACE(sizeof(fd))];
    } buf;

    memset(&buf, 0, sizeof(buf));

    hdr.msg_control = &buf.data;
    hdr.msg_controllen = sizeof(buf.data);

    cmsghdr* msg = CMSG_FIRSTHDR(&hdr);

    msg->cmsg_len = CMSG_LEN(sizeof(fd));
    msg->cmsg_level = SOL_SOCKET;
    msg->cmsg_type = SCM_RIGHTS;
    *(int*)CMSG_DATA(msg) = fd;
    
    if (sendmsg(tgt, &hdr, 0) < 0)
        throw errno;
}

Attr* getAttributes(int fd) {
    sockaddr raddr;
    socklen_t raddrSize = sizeof(raddr);

    getpeername(fd, &raddr, &raddrSize);

    sockaddr laddr;
    socklen_t laddrSize = sizeof(laddr);

    getsockname(fd, &laddr, &laddrSize);

    Attr* attrs = new Attr[4]{
        {
            ATTR_CLIENT_ADDR,
            new char[40]
        },
        {
            ATTR_CLIENT_PORT,
            new char[6]
        },
        {
            ATTR_SERVER_ADDR,
            new char[40]
        },
        {
            ATTR_SERVER_PORT,
            new char[6]
        }
    };

    getnameinfo(&raddr, raddrSize, attrs[0].value, 40, attrs[1].value, 6, NI_NUMERICHOST | NI_NUMERICSERV);
    getnameinfo(&laddr, laddrSize, attrs[2].value, 40, attrs[3].value, 6, NI_NUMERICHOST | NI_NUMERICSERV);

    return attrs;
}

void passFdToService(int fd, const char* path) {
    int ufd = socket(AF_UNIX, SOCK_STREAM, 0);

    if (ufd == -1)
        throw errno;

    sockaddr_un addr { AF_UNIX };
    strcpy(addr.sun_path, path);

    if (connect(ufd, (sockaddr*)&addr, sizeof(sa_family_t) + strlen(path)) != 0)
        throw errno;
    
    sendFdToFd(ufd, fd);

    Attr* attrs = getAttributes(fd);
    writeAttrs(ufd, attrs, 4);

    delete[] attrs;

    if (close(ufd) != 0)
        throw errno;

    if (close(fd) != 0)
        throw errno;
}

const char postscreen_path[] = "/var/spool/postfix/private/postscreen";

void passToPostscreen(int fd) {
    passFdToService(fd, postscreen_path);
}

const char wrapped_path[] = "/var/spool/postfix/private/wrapped";

void passToWrapped(int fd) {
    passFdToService(fd, wrapped_path);
}

void serverLoop() {
    int sfd = 6; // postfix master predefines this.

    Poll poll{sfd};

    do {
        Result waitResult = poll.wait();
        int fd = waitResult.fd;

        if (fd == sfd) {
            if (waitResult.event == Result::CLOSE)
                continue;

            int newfd = accept(fd, nullptr, nullptr);

            poll.add(newfd, chrono::steady_clock::now() + 2s);
        } else {
            if (waitResult.event == Result::CLOSE) { // TODO: Detect if it actually closed and shortcut it.
                poll.remove(fd);

                if (fd != sfd)
                    passToPostscreen(fd);

                continue;
            }

            switch (isPregreet(fd)) {
                case BOOL_RESULT::TRUE:
                    poll.remove(fd);
                    passToPostscreen(fd);
                    break;
                case BOOL_RESULT::FALSE:
                    poll.remove(fd);
                    passToWrapped(fd);
                    break;
                default: break;
            }
        }
    } while (!poll.empty());
}

// Currently does nothing, needs to parse args
int main() {
    serverLoop();
}
