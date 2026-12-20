/**
 * @file msgbus_unix_socket_transport.cpp
 * @brief 默认外部总线通道：Unix domain SOCK_SEQPACKET，每个 peer 一条独立双向通道。
 */

#include "msgbus_unix_socket_transport.hpp"
#include "msgbus.h"

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <system_error>
#include <utility>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

namespace msgbus
{
namespace
{

constexpr const char* kDefaultSocketDir = "/tmp/hubapp_msg_bus";

/** @brief 单条消息总容量，头部 + payload，= 4096。 */
constexpr std::size_t kMsgPacketCapacity = detail::kMsgHeaderSize + kMsgPayloadCapacity;

static_assert(kMsgPacketCapacity == 4096, "message packet must fit in 4096 bytes");

/** @brief 每个 socket buffer 预留的最大包数量。 */
constexpr int kSeqPacketBufferedPacketHint = 16;

/** @brief seqpacket socket 发送/接收缓冲大小，单位字节。 */
constexpr int kSeqPacketSocketBufferBytes = static_cast<int>(kMsgPacketCapacity) * kSeqPacketBufferedPacketHint;

/** @brief 外部 socket 单次 I/O 超时，单位毫秒。 */
constexpr int kSeqPacketIoTimeoutMs = 1000;

/** @brief 关闭 fd 并把调用方保存的 fd 置为 -1。 */
void close_fd(int* fd)
{
    if (fd != nullptr && *fd >= 0)
    {
        ::close(*fd);
        *fd = -1;
    }
}

/** @brief 对 fd 执行双向 shutdown（唤醒阻塞 I/O）。 */
void shutdown_fd(int fd)
{
    if (fd >= 0)
    {
        ::shutdown(fd, SHUT_RDWR);
    }
}

/** @brief 设置 FD_CLOEXEC。0 成功 -1 失败。 */
int set_close_on_exec(int fd)
{
    if (fd < 0)
        return -1;
    const int flags = ::fcntl(fd, F_GETFD);
    if (flags < 0)
        return -1;
    return (::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0) ? 0 : -1;
}

/** @brief 设置 seqpacket socket buffer。0 成功 -1 失败。 */
int set_seqpacket_buffer(int fd, int buffer_bytes)
{
    if (fd < 0 || buffer_bytes <= 0)
        return -1;
    if (::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer_bytes, sizeof(buffer_bytes)) != 0)
        return -1;
    return (::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer_bytes, sizeof(buffer_bytes)) == 0) ? 0 : -1;
}

/** @brief 设置外部 socket 超时。0 成功 -1 失败。 */
int set_io_timeout(int fd)
{
    timeval tv;
    tv.tv_sec = kSeqPacketIoTimeoutMs / 1000;
    tv.tv_usec = static_cast<suseconds_t>(kSeqPacketIoTimeoutMs % 1000) * 1000;
    if (::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0)
        return -1;
    return (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0) ? 0 : -1;
}

/** @brief 发送一条完整 seqpacket。0 成功，-1 参数非法或 I/O 失败。 */
int send_seqpacket(int fd, const void* data, std::size_t data_len)
{
    if (fd < 0 || data == nullptr || data_len == 0 || data_len > kMsgPacketCapacity)
    {
        errno = EINVAL;
        return -1;
    }
    for (;;)
    {
        const ssize_t sent = ::send(fd, data, data_len, MSG_NOSIGNAL);
        if (sent == static_cast<ssize_t>(data_len))
            return 0;
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent < 0)
            return -1;
        errno = EIO;
        return -1;
    }
}

/** @brief 接收一条完整 seqpacket。0 成功，-1 fd 无效、连接关闭或截断。 */
int recv_seqpacket(int fd, std::vector<std::uint8_t>* out)
{
    if (fd < 0 || out == nullptr)
        return -1;

    std::vector<std::uint8_t> buf(kMsgPacketCapacity);
    for (;;)
    {
        std::memset(buf.data(), 0, buf.size());
        const ssize_t received = ::recv(fd, buf.data(), buf.size(), 0);
        if (received < 0 && errno == EINTR)
            continue;
        if (received <= 0)
            return -1;

        const std::size_t n = static_cast<std::size_t>(received);
        if (n < detail::kMsgHeaderSize)
        {
            errno = EPROTO;
            return -1;
        }
        out->assign(buf.data(), buf.data() + n);
        return 0;
    }
}

enum class SocketPathState { kLive, kStale, kBlocked };

std::string socket_dir_or_default(const std::string& d)
{
    return d.empty() ? std::string(kDefaultSocketDir) : d;
}

/** @brief 通道路径：接收方拥有，格式 bus_<owner>_<peer>.seqpacket。 */
std::string make_socket_path(const std::string& socket_dir, BusId owner, BusId peer)
{
    return socket_dir_or_default(socket_dir) + "/bus_" + std::to_string(owner) + "_" +
           std::to_string(peer) + ".seqpacket";
}

bool fill_unix_addr(const std::string& path, sockaddr_un* addr, socklen_t* addr_len)
{
    if (addr == nullptr || addr_len == nullptr || path.empty() || path.size() >= sizeof(addr->sun_path))
        return false;
    std::memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    std::memcpy(addr->sun_path, path.c_str(), path.size() + 1);
    *addr_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
    return true;
}

int ensure_socket_dir(const std::string& d)
{
    struct stat st;
    if (::stat(d.c_str(), &st) == 0)
        return S_ISDIR(st.st_mode) ? 0 : -1;
    if (errno != ENOENT)
        return -1;
    return (::mkdir(d.c_str(), 0755) == 0) ? 0 : -1;
}

SocketPathState probe_socket_path(const std::string& path)
{
    struct stat st;
    if (::lstat(path.c_str(), &st) != 0)
        return (errno == ENOENT) ? SocketPathState::kStale : SocketPathState::kBlocked;
    if (!S_ISSOCK(st.st_mode))
        return SocketPathState::kBlocked;

    sockaddr_un addr;
    socklen_t addr_len = 0;
    if (!fill_unix_addr(path, &addr, &addr_len))
        return SocketPathState::kBlocked;

    int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return SocketPathState::kBlocked;
    const int ret = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), addr_len);
    const int saved_errno = errno;
    close_fd(&fd);
    if (ret == 0)
        return SocketPathState::kLive;
    return (saved_errno == ECONNREFUSED || saved_errno == ENOENT) ? SocketPathState::kStale
                                                                  : SocketPathState::kBlocked;
}

} // namespace

UnixSocketChannel::UnixSocketChannel(BusId peer_bus_id, UnixSocketOptions options)
    : peer_bus_id_(peer_bus_id), options_(std::move(options))
{
    options_.socket_dir = socket_dir_or_default(options_.socket_dir);
}

UnixSocketChannel::~UnixSocketChannel() { stop(); }

bool UnixSocketChannel::config_valid() const
{
    return detail::bus_id_valid(local_bus_id_) && detail::bus_id_valid(peer_bus_id_) &&
           peer_bus_id_ != local_bus_id_ && options_.listen_backlog > 0;
}

int UnixSocketChannel::open(BusId local_bus_id)
{
    if (local_bus_id_ != 0 || listen_fd_.load(std::memory_order_acquire) >= 0)
        return -1;

    local_bus_id_ = local_bus_id;
    if (!config_valid())
        return -1;

    local_socket_path_ = make_socket_path(options_.socket_dir, local_bus_id_, peer_bus_id_);

    if (ensure_socket_dir(options_.socket_dir) != 0)
    {
        std::fprintf(stderr, "[msg_bus] invalid socket dir %s: %s\n",
                     options_.socket_dir.c_str(), std::strerror(errno));
        return -1;
    }

    sockaddr_un addr;
    socklen_t addr_len = 0;
    if (!fill_unix_addr(local_socket_path_, &addr, &addr_len))
    {
        std::fprintf(stderr, "[msg_bus] socket path too long: %s\n", local_socket_path_.c_str());
        return -1;
    }

    int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
    {
        std::fprintf(stderr, "[msg_bus] socket failed: %s\n", std::strerror(errno));
        return -1;
    }

    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), addr_len) != 0)
    {
        const int bind_errno = errno;
        if (bind_errno != EADDRINUSE || probe_socket_path(local_socket_path_) != SocketPathState::kStale)
        {
            std::fprintf(stderr, "[msg_bus] bind(%s) failed: %s\n",
                         local_socket_path_.c_str(), std::strerror(bind_errno));
            close_fd(&fd);
            return -1;
        }
        ::unlink(local_socket_path_.c_str());
        if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), addr_len) != 0)
        {
            std::fprintf(stderr, "[msg_bus] bind(%s) after stale unlink failed: %s\n",
                         local_socket_path_.c_str(), std::strerror(errno));
            close_fd(&fd);
            return -1;
        }
    }

    if (::listen(fd, options_.listen_backlog) != 0)
    {
        std::fprintf(stderr, "[msg_bus] listen(%s) failed: %s\n",
                     local_socket_path_.c_str(), std::strerror(errno));
        close_fd(&fd);
        ::unlink(local_socket_path_.c_str());
        return -1;
    }

    listen_fd_.store(fd, std::memory_order_release);
    return 0;
}

int UnixSocketChannel::start(ChannelReceiveHandler handler)
{
    const int listen_fd = listen_fd_.load(std::memory_order_acquire);
    if (listen_fd < 0 || running_.load(std::memory_order_relaxed) || !handler)
        return -1;

    receive_handler_ = std::move(handler);
    running_.store(true, std::memory_order_relaxed);
    try
    {
        accept_thread_ = std::thread([this, listen_fd] { accept_loop(listen_fd); });
    }
    catch (const std::system_error&)
    {
        running_.store(false, std::memory_order_relaxed);
        receive_handler_ = ChannelReceiveHandler();
        return -1;
    }
    return 0;
}

void UnixSocketChannel::stop()
{
    running_.store(false, std::memory_order_relaxed);
    const int fd = listen_fd_.exchange(-1, std::memory_order_acq_rel);
    if (fd >= 0)
    {
        shutdown_fd(fd);
        ::close(fd);
    }
    if (accept_thread_.joinable())
        accept_thread_.join();
    if (!local_socket_path_.empty())
        ::unlink(local_socket_path_.c_str());
    receive_handler_ = ChannelReceiveHandler();
}

int UnixSocketChannel::send(Topic topic, const void* data, std::uint32_t data_len)
{
    if (!running_.load(std::memory_order_relaxed) || !packet_topic_valid(topic) ||
        !detail::payload_length_valid(data_len) || (data_len > 0 && data == nullptr))
        return -1;

    /* 构造 msgbus_msg_t 头 + payload；user_id 表示来源 bus id。 */
    const std::size_t total = detail::packet_total_size(data_len);
    std::vector<std::uint8_t> packet(total);
    auto* hdr = reinterpret_cast<msgbus_msg_t*>(packet.data());
    hdr->topic = static_cast<msgbus_topic_t>(topic);
    hdr->len = data_len;
    hdr->user_id = static_cast<msgbus_user_t>(local_bus_id_);
    if (data_len > 0)
        std::memcpy(packet.data() + detail::kMsgHeaderSize, data, data_len);

    /* 对端为接收方：连接 bus_<peer>_<local>.seqpacket。 */
    const std::string path = make_socket_path(options_.socket_dir, peer_bus_id_, local_bus_id_);
    sockaddr_un addr;
    socklen_t addr_len = 0;
    if (!fill_unix_addr(path, &addr, &addr_len))
        return -1;

    int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    if (set_io_timeout(fd) != 0 || set_seqpacket_buffer(fd, kSeqPacketSocketBufferBytes) != 0)
    {
        close_fd(&fd);
        return -1;
    }

    int ret = -1;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), addr_len) == 0)
        ret = send_seqpacket(fd, packet.data(), packet.size());
    close_fd(&fd);
    return ret;
}

void UnixSocketChannel::accept_loop(int listen_fd)
{
    while (running_.load(std::memory_order_relaxed))
    {
        int fd = ::accept(listen_fd, nullptr, nullptr);
        if (fd < 0)
        {
            if (errno == EINTR) continue;
            if (running_.load(std::memory_order_relaxed))
                std::fprintf(stderr, "[msg_bus] accept(%s) failed: %s\n",
                             local_socket_path_.c_str(), std::strerror(errno));
            break;
        }
        if (!running_.load(std::memory_order_relaxed))
        {
            close_fd(&fd);
            break;
        }
        if (set_close_on_exec(fd) != 0 || set_io_timeout(fd) != 0 ||
            set_seqpacket_buffer(fd, kSeqPacketSocketBufferBytes) != 0)
        {
            std::fprintf(stderr, "[msg_bus] accepted socket setup failed\n");
            close_fd(&fd);
            continue;
        }
        receive_one_packet(fd);
        close_fd(&fd);
    }
}

void UnixSocketChannel::receive_one_packet(int fd)
{
    std::vector<std::uint8_t> packet;
    if (recv_seqpacket(fd, &packet) != 0)
    {
        std::fprintf(stderr, "[msg_bus] recv external packet failed: %s\n", std::strerror(errno));
        return;
    }

    if (packet.size() < detail::kMsgHeaderSize)
    {
        std::fprintf(stderr, "[msg_bus] invalid external packet: too short\n");
        return;
    }
    const auto* hdr = reinterpret_cast<const msgbus_msg_t*>(packet.data());
    if (!packet_topic_valid(hdr->topic) || !detail::payload_length_valid(hdr->len))
    {
        std::fprintf(stderr, "[msg_bus] invalid external packet header\n");
        return;
    }
    if (packet.size() != detail::packet_total_size(hdr->len))
    {
        std::fprintf(stderr, "[msg_bus] external packet size mismatch\n");
        return;
    }

    const BusId src_bus_id = static_cast<BusId>(hdr->user_id);
    if (src_bus_id != peer_bus_id_)
    {
        std::fprintf(stderr, "[msg_bus] external packet from unexpected bus %u (expect %u)\n",
                     src_bus_id, peer_bus_id_);
        return;
    }

    const void* payload = (hdr->len > 0) ? packet.data() + detail::kMsgHeaderSize : nullptr;
    const int data_len = static_cast<int>(hdr->len);

    if (receive_handler_ && receive_handler_(static_cast<Topic>(hdr->topic), payload, data_len) != 0)
        std::fprintf(stderr, "[msg_bus] external receive handler failed\n");
}

std::unique_ptr<BusManager> make_unix_socket_bus_manager(
    BusConfig config, std::vector<BusId> peer_bus_ids, UnixSocketOptions options)
{
    auto manager = std::make_unique<BusManager>(std::move(config));

    std::vector<BusId> added;
    for (BusId peer : peer_bus_ids)
    {
        bool exists = false;
        for (BusId item : added)
        {
            if (item == peer) { exists = true; break; }
        }
        if (exists)
            continue;

        added.push_back(peer);
        manager->add_external_bus(std::make_unique<UnixSocketChannel>(peer, options));
    }
    return manager;
}

} // namespace msgbus
