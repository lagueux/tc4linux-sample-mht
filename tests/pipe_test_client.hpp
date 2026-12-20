#pragma once

#include <tc4/pluginsdk/payloads.hpp>
#include <tc4/pluginsdk/wire.hpp>

#include <QByteArray>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace mht::testutil {

// Drives a spawned plugin binary over POSIX stdin/stdout/stderr pipes using SDK 2 framing.
class PipeTestClient {
  public:
    PipeTestClient() {
        static_cast<void>(std::signal(SIGPIPE, SIG_IGN));
        if (::pipe2(toServer_, O_CLOEXEC) != 0 || ::pipe2(fromServer_, O_CLOEXEC) != 0 ||
            ::pipe2(stderrPipe_, O_CLOEXEC) != 0) {
            throw std::runtime_error("pipe2 failed");
        }
    }

    ~PipeTestClient() { stop(); }

    PipeTestClient(const PipeTestClient &) = delete;
    PipeTestClient &operator=(const PipeTestClient &) = delete;

    void launchProcess(const std::string &executablePath) {
        posix_spawn_file_actions_t actions{};
        if (::posix_spawn_file_actions_init(&actions) != 0) {
            throw std::runtime_error("posix_spawn_file_actions_init failed");
        }
        ::posix_spawn_file_actions_adddup2(&actions, toServer_[0], STDIN_FILENO);
        ::posix_spawn_file_actions_adddup2(&actions, fromServer_[1], STDOUT_FILENO);
        ::posix_spawn_file_actions_adddup2(&actions, stderrPipe_[1], STDERR_FILENO);
        ::posix_spawn_file_actions_addclose(&actions, toServer_[0]);
        ::posix_spawn_file_actions_addclose(&actions, toServer_[1]);
        ::posix_spawn_file_actions_addclose(&actions, fromServer_[0]);
        ::posix_spawn_file_actions_addclose(&actions, fromServer_[1]);
        ::posix_spawn_file_actions_addclose(&actions, stderrPipe_[0]);
        ::posix_spawn_file_actions_addclose(&actions, stderrPipe_[1]);

        std::string arg0 = executablePath;
        char *argv[] = {arg0.data(), nullptr};
        const int rc =
            ::posix_spawn(&childPid_, executablePath.c_str(), &actions, nullptr, argv, environ);
        ::posix_spawn_file_actions_destroy(&actions);
        if (rc != 0) {
            throw std::runtime_error("posix_spawn failed for " + executablePath);
        }
        closeFd(toServer_[0]);
        closeFd(fromServer_[1]);
        closeFd(stderrPipe_[1]);
    }

    void sendRaw(const QByteArray &bytes) {
        std::size_t done = 0;
        const auto total = static_cast<std::size_t>(bytes.size());
        while (done < total) {
            const ssize_t n = ::write(
                toServer_[1], std::next(bytes.constData(), static_cast<std::ptrdiff_t>(done)),
                total - done);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                throw std::runtime_error("write to plugin pipe failed");
            }
            done += static_cast<std::size_t>(n);
        }
    }

    void sendRequest(int id, std::string method, QByteArray payload = {}) {
        using namespace tc4::pluginsdk;
        sendRaw(checkedFrame(encode(Request{
            .id = id, .method = std::move(method), .payload = std::move(payload)})));
    }

    template <typename T> void sendRequest(int id, std::string method, const T &payload) {
        sendRequest(id, std::move(method), tc4::pluginsdk::encodePayload(payload));
    }

    tc4::pluginsdk::Hello sendHello(int services = tc4::pluginsdk::hostsvc::singleReplyKeepAlive |
                                                   tc4::pluginsdk::hostsvc::requestCancellation,
                                    int id = 1) {
        using namespace tc4::pluginsdk;
        sendRequest(id,
                    method::hello,
                    HostHello{.hostVersion = "1.0.0",
                              .minimumSDKVersion = kMinimumSdkVersion,
                              .sdkVersion = kSdkVersion,
                              .services = services});
        const auto response = readResponse();
        if (!response || response->error || !response->payload) {
            throw std::runtime_error("hello failed");
        }
        const auto decoded = decodePayload<Hello>(*response->payload);
        if (!decoded) {
            throw std::runtime_error("invalid hello response");
        }
        return *decoded;
    }

    std::optional<tc4::pluginsdk::Response>
    readResponse(std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
        using namespace tc4::pluginsdk;
        QByteArray header;
        if (!readExact(header, kFrameHeaderBytes, timeout)) {
            return std::nullopt;
        }
        const std::size_t len = frameLength(header);
        QByteArray body;
        if (!readExact(body, len, timeout)) {
            return std::nullopt;
        }
        return decodeResponse(body);
    }

    std::vector<tc4::pluginsdk::Response>
    readAllFor(int requestId, std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
        std::vector<tc4::pluginsdk::Response> out;
        for (;;) {
            const auto frame = readResponse(timeout);
            if (!frame) {
                break;
            }
            if (frame->id == requestId) {
                out.push_back(*frame);
                if (frame->isFinal || frame->error) {
                    break;
                }
            }
        }
        return out;
    }

    QByteArray drainStderr() {
        QByteArray out;
        if (stderrPipe_[0] < 0) {
            return out;
        }
        char buf[4096];
        for (;;) {
            pollfd pfd{.fd = stderrPipe_[0], .events = POLLIN, .revents = 0};
            const int ready = ::poll(&pfd, 1, 50);
            if (ready <= 0) {
                break;
            }
            const ssize_t n = ::read(stderrPipe_[0], buf, sizeof(buf));
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                break;
            }
            out.append(buf, static_cast<qsizetype>(n));
        }
        return out;
    }

    QByteArray readTrailingStdout() {
        QByteArray out;
        if (fromServer_[0] < 0) {
            return out;
        }
        char buf[1024];
        for (;;) {
            const ssize_t n = ::read(fromServer_[0], buf, sizeof(buf));
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                break;
            }
            out.append(buf, static_cast<qsizetype>(n));
        }
        return out;
    }

    void closeInput() { closeFd(toServer_[1]); }

    int finish() {
        closeInput();
        return waitServer();
    }

    int waitServer() {
        if (childPid_ > 0) {
            int status = 0;
            ::waitpid(childPid_, &status, 0);
            childPid_ = -1;
            if (WIFEXITED(status)) {
                exitCode_ = WEXITSTATUS(status);
            } else {
                exitCode_ = 1;
            }
        }
        closeFd(toServer_[0]);
        closeFd(toServer_[1]);
        closeFd(fromServer_[0]);
        closeFd(fromServer_[1]);
        closeFd(stderrPipe_[0]);
        closeFd(stderrPipe_[1]);
        return exitCode_;
    }

  private:
    void stop() {
        closeInput();
        static_cast<void>(waitServer());
    }

    bool readExact(QByteArray &buf, std::size_t count, std::chrono::milliseconds timeout) {
        buf.resize(static_cast<qsizetype>(count));
        std::size_t got = 0;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (got < count) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (remaining.count() <= 0) {
                return false;
            }
            pollfd pfd{.fd = fromServer_[0], .events = POLLIN, .revents = 0};
            const int ready = ::poll(&pfd, 1, static_cast<int>(remaining.count()));
            if (ready < 0 && errno == EINTR) {
                continue;
            }
            if (ready <= 0) {
                return false;
            }
            const ssize_t n = ::read(
                fromServer_[0], std::next(buf.data(), static_cast<std::ptrdiff_t>(got)),
                count - got);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                return false;
            }
            got += static_cast<std::size_t>(n);
        }
        return true;
    }

    static void closeFd(int &fd) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }

    int toServer_[2]{-1, -1};
    int fromServer_[2]{-1, -1};
    int stderrPipe_[2]{-1, -1};
    pid_t childPid_ = -1;
    int exitCode_ = -1;
};

} // namespace mht::testutil
