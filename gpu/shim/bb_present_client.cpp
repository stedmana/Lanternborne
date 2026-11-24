// bbport: see bb_present_client.h.
#ifdef __ANDROID__
#include "bb_present_client.h"

#include <android/hardware_buffer.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <thread>

#include "bb_present_proto.h"
#include "bbport_vblank_lock.h"

namespace BbPresent {

namespace {
const char* SocketPath() {
    const char* path = std::getenv("BB_PRESENT_SOCKET");
    return path && *path ? path : nullptr;
}

/// bbport (save on pause): the connected client, for the save thread's answer (SAVED goes out
/// under the client's send_mutex, never between a BUFFER message and its buffer).
std::mutex live_mutex;
Client* live = nullptr;

std::atomic<bool (*)()> save_handler{nullptr};

/// BB_SAVE_ON_PAUSE=0: HELLO does not ask for SAVE (the app then stops the game at once).
bool SaveOnPause() {
    const char* env = std::getenv("BB_SAVE_ON_PAUSE");
    return !(env && env[0] == '0');
}

/// The save thread: runs the handler for the newest SAVE request and answers it. Started at the
/// first request, it lives as long as the process (it only waits between requests).
struct SaveWorker {
    std::mutex mutex;
    std::condition_variable wake;
    unsigned long long wanted = 0, done = 0;
    bool started = false;
};
SaveWorker& Saver() {
    static auto* worker = new SaveWorker; // never destroyed: the thread may outlive static destructors
    return *worker;
}

void RequestSave(unsigned long long id) {
    auto& worker = Saver();
    {
        std::scoped_lock lock{worker.mutex};
        worker.wanted = id;
        if (!worker.started) {
            worker.started = true;
            std::thread([&worker] {
                pthread_setname_np(pthread_self(), "bb:SaveNow");
                for (;;) {
                    unsigned long long request;
                    {
                        std::unique_lock lock{worker.mutex};
                        worker.wake.wait(lock, [&] { return worker.wanted != worker.done; });
                        request = worker.wanted;
                    }
                    const auto handler = save_handler.load(std::memory_order_acquire);
                    const bool wrote = handler ? handler() : false;
                    {
                        std::scoped_lock lock{worker.mutex};
                        worker.done = request;
                    }
                    AnswerSave(request, wrote);
                }
            }).detach();
        }
    }
    worker.wake.notify_one();
}
} // namespace

void AnswerSave(unsigned long long id, bool wrote) {
    std::scoped_lock lock{live_mutex};
    if (!live) {
        return; // the connection is gone: nobody waits for the answer
    }
    std::scoped_lock send_lock{live->send_mutex};
    if (live->fd < 0) {
        return;
    }
    bb_present_msg saved = bb_present_make(BB_PRESENT_SAVED);
    saved.frame = id;
    saved.flags = wrote ? 1u : 0u;
    const int result = bb_present_send(live->fd, &saved, -1);
    if (result != 0) {
        std::printf("Present: answering SAVE failed: %s\n", std::strerror(-result));
    }
}

void Client::SetSaveHandler(bool (*handler)()) {
    save_handler.store(handler, std::memory_order_release);
}

Client::~Client() {
    Disconnect();
}

bool Client::Configured() {
    return SocketPath() != nullptr;
}

bool Client::VsyncRequested() {
    const char* value = std::getenv("BB_VSYNC");
    return value && std::strtol(value, nullptr, 10) != 0;
}

bool Client::Connect(u32 width, u32 height, u32 format, u32 count, bool fifo, bool hdr10) {
    const char* path = SocketPath();
    if (!path) {
        return false;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (std::strlen(path) >= sizeof addr.sun_path) {
        std::printf("Present: BB_PRESENT_SOCKET is too long for a socket path: %s\n", path);
        return false;
    }
    std::strcpy(addr.sun_path, path);
    // The app creates the socket when it starts the display, normally before the game: wait a
    // while all the same (30 s) rather than give up on a slow start.
    int sock = -1;
    int err = 0;
    for (int attempt = 0; attempt < 300; ++attempt) {
        sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (sock < 0) {
            std::printf("Present: socket: %s\n", std::strerror(errno));
            return false;
        }
        if (connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0) {
            err = 0;
            break;
        }
        err = errno;
        close(sock);
        sock = -1;
        if (attempt == 0) {
            std::printf("Present: waiting for the app at %s (%s)\n", path, std::strerror(err));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (sock < 0) {
        std::printf("Present: cannot connect to %s: %s\n", path, std::strerror(err));
        return false;
    }
    fd = sock;
    hello_count = count;
    bb_present_msg hello = bb_present_make(BB_PRESENT_HELLO);
    hello.generation = 1;
    hello.width = width;
    hello.height = height;
    hello.format = format;
    hello.count = count;
    hello.flags = (fifo ? BB_PRESENT_FLAG_FIFO : 0) | (hdr10 ? BB_PRESENT_FLAG_HDR10 : 0);
    hdr10_mode = false;
    // Optional parts (bb_present_proto.h): an app without them answers without the bits.
    if (save_handler.load(std::memory_order_acquire) && SaveOnPause()) {
        hello.flags |= BB_PRESENT_FLAG_SAVE;
    }
    if (BbVblankLock::Enabled()) {
        hello.flags |= BB_PRESENT_FLAG_VSYNC;
    }
    if (!SendRaw(&hello, -1)) {
        Disconnect();
        return false;
    }
    pollfd pfd{fd, POLLIN, 0};
    if (poll(&pfd, 1, 10000) <= 0) {
        std::printf("Present: the app did not answer HELLO within 10 s\n");
        Disconnect();
        return false;
    }
    bb_present_msg answer;
    int answer_fd = -1;
    const int result = bb_present_recv(fd, &answer, &answer_fd, 0);
    if (answer_fd >= 0) {
        close(answer_fd);
    }
    if (result != 0 || answer.type != BB_PRESENT_HELLO || answer.version != BB_PRESENT_VERSION) {
        std::printf("Present: bad answer to HELLO (result %d, type %u, version %u, ours %u)\n",
                    result, result == 0 ? unsigned(answer.type) : 0u,
                    result == 0 ? unsigned(answer.version) : 0u, BB_PRESENT_VERSION);
        Disconnect();
        return false;
    }
    if ((answer.flags & BB_PRESENT_FLAG_FIFO) != (hello.flags & BB_PRESENT_FLAG_FIFO)) {
        // Same protocol version, so the app knows the flag: it only answers what it will do.
        std::printf("Present: the app does not show frames the way asked (flags %#x, answered %#x)\n",
                    hello.flags, answer.flags);
    }
    fifo_mode = fifo;
    // bbport (Lantern S1-F92): an app without the HDR10 flag masks it out of its answer.
    hdr10_mode = hdr10 && (answer.flags & BB_PRESENT_FLAG_HDR10) != 0;
    if (hdr10) {
        std::printf("Present: HDR10 frames %s\n",
                    hdr10_mode ? "accepted by the app" : "not accepted by the app: SDR frames");
    }
    std::printf("Present: connected to the app (protocol %u), %u buffers %ux%u, %s\n", answer.version,
                count, width, height,
                (answer.flags & BB_PRESENT_FLAG_FIFO) ? "VSync on (every frame shown for a refresh)"
                                                      : "VSync off (newest frame shown)");
    if (hello.flags & (BB_PRESENT_FLAG_SAVE | BB_PRESENT_FLAG_VSYNC)) {
        std::printf("Present: save on pause %s, vsync times %s\n",
                    (answer.flags & BB_PRESENT_FLAG_SAVE)  ? "on"
                    : (hello.flags & BB_PRESENT_FLAG_SAVE) ? "off (the app does not know it)"
                                                           : "off",
                    (answer.flags & BB_PRESENT_FLAG_VSYNC)  ? "from the app"
                    : (hello.flags & BB_PRESENT_FLAG_VSYNC) ? "off (the app does not know them)"
                                                            : "off");
    }
    {
        std::scoped_lock lock{live_mutex};
        live = this;
    }
    return true;
}

bool Client::SendRaw(const void* msg, int fence_fd) {
    const int result = bb_present_send(fd, static_cast<const bb_present_msg*>(msg), fence_fd);
    if (result != 0) {
        std::printf("Present: send failed: %s\n", std::strerror(-result));
        return false;
    }
    return true;
}

bool Client::SetFifo(bool fifo) {
    if (fifo == fifo_mode) {
        return true;
    }
    fifo_mode = fifo;
    if (fd < 0) {
        return false;
    }
    bb_present_msg mode = bb_present_make(BB_PRESENT_MODE);
    mode.flags = fifo ? BB_PRESENT_FLAG_FIFO : 0;
    std::scoped_lock lock{send_mutex};
    if (!SendRaw(&mode, -1)) {
        return false;
    }
    std::printf("Present: %s\n", fifo ? "VSync on (every frame shown for a refresh)"
                                       : "VSync off (newest frame shown)");
    std::fflush(stdout);
    return true;
}

bool Client::BeginGeneration(u32 generation, u32 width, u32 height, u32 format, u32 count) {
    if (fd < 0) {
        return false;
    }
    if (generation == 1) {
        return true; // announced by the HELLO of Connect
    }
    bb_present_msg reset = bb_present_make(BB_PRESENT_RESET);
    reset.generation = generation;
    reset.width = width;
    reset.height = height;
    reset.format = format;
    reset.count = count;
    std::scoped_lock lock{send_mutex};
    return SendRaw(&reset, -1);
}

bool Client::SendBuffer(u32 generation, u32 index, u32 width, u32 height, u32 format,
                        AHardwareBuffer* buffer) {
    if (fd < 0) {
        return false;
    }
    bb_present_msg msg = bb_present_make(BB_PRESENT_BUFFER);
    msg.generation = generation;
    msg.index = index;
    msg.width = width;
    msg.height = height;
    msg.format = format;
    std::scoped_lock lock{send_mutex};
    if (!SendRaw(&msg, -1)) {
        return false;
    }
    const int result = AHardwareBuffer_sendHandleToUnixSocket(buffer, fd);
    if (result != 0) {
        std::printf("Present: sending buffer %u failed: %s\n", index, std::strerror(-result));
        return false;
    }
    return true;
}

bool Client::SendFrame(u32 generation, u32 index, u64 frame, u32 width, u32 height,
                       int acquire_fd) {
    if (fd < 0) {
        return false;
    }
    bb_present_msg msg = bb_present_make(BB_PRESENT_FRAME);
    msg.generation = generation;
    msg.index = index;
    msg.frame = frame;
    msg.width = width;
    msg.height = height;
    std::scoped_lock lock{send_mutex};
    return SendRaw(&msg, acquire_fd);
}

int Client::WaitRelease(Release& out, int timeout_ms) {
    if (fd < 0) {
        return -1;
    }
    for (;;) {
        pollfd pfd{fd, POLLIN, 0};
        const int ready = poll(&pfd, 1, timeout_ms);
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready == 0) {
            return 0;
        }
        if (ready < 0) {
            std::printf("Present: poll: %s\n", std::strerror(errno));
            return -1;
        }
        bb_present_msg msg;
        int received_fd = -1;
        const int result = bb_present_recv(fd, &msg, &received_fd, MSG_DONTWAIT);
        if (result == -EAGAIN) {
            continue;
        }
        if (result != 0) {
            if (result != -ECONNRESET) {
                std::printf("Present: receive failed: %s\n", std::strerror(-result));
            }
            return -1;
        }
        if (msg.type == BB_PRESENT_BYE) {
            if (received_fd >= 0) {
                close(received_fd);
            }
            return -1;
        }
        if (msg.type != BB_PRESENT_RELEASE) {
            if (received_fd >= 0) {
                close(received_fd);
            }
            if (msg.type == BB_PRESENT_SAVE) {
                RequestSave(msg.frame); // answered by the save thread (SAVED)
            } else if (msg.type == BB_PRESENT_VSYNC) {
                BbVblankLock::Feed(static_cast<std::int64_t>(msg.frame));
            }
            continue; // anything else: not for us (a newer app's message)
        }
        out.generation = msg.generation;
        out.index = msg.index;
        out.frame = msg.frame;
        out.fence_fd = received_fd;
        return 1;
    }
}

void Client::Disconnect() {
    {
        std::scoped_lock lock{live_mutex};
        if (live == this) {
            live = nullptr;
        }
    }
    std::scoped_lock send_lock{send_mutex}; // the save thread's answer goes out under it
    if (fd >= 0) {
        bb_present_msg bye = bb_present_make(BB_PRESENT_BYE);
        bb_present_send(fd, &bye, -1);
        close(fd);
        fd = -1;
    }
}

} // namespace BbPresent
#endif
