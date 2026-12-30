#include <communications/ethernet/ethernet_socket.h>

#include <communications/ethernet/ethernet_address_factory.h>
#include <communications/ethernet/ethernet_context.h>
#include <communications/ethernet/ethernet_tools.h>
#include <kommpot_core.h>

#ifdef _WIN32
// clang-format off
#    include <winsock2.h>
#    include <ws2tcpip.h>
#    include <iphlpapi.h>
#    pragma comment(lib, "ws2_32.lib")
#    pragma comment(lib, "iphlpapi.lib")
// clang-format on
#else
#    include <arpa/inet.h>
#    include <cerrno>
#    include <fcntl.h>
#    include <net/route.h>
#    include <netdb.h>
#    include <netinet/if_ether.h>
#    include <netinet/in.h>
#    include <sys/socket.h>
#    include <unistd.h>

#    ifdef __linux__
#        include <cstdio>
#        include <fstream>
#        include <sstream>
#    endif

#    ifdef __APPLE__
#        include <communications/ethernet/ethernet_arp_parser.h>
#        include <net/if_dl.h>
#        include <optional>
#        include <spawn.h>
#        include <sys/sysctl.h>
#        include <sys/wait.h>
#        include <vector>
#    endif

#    ifndef SA_SIZE
#        define SA_SIZE(sa)                                                                        \
            (((sa) == NULL)                                                                        \
                    ? sizeof(long)                                                                 \
                    : ((sa)->sin_len == 0 ? sizeof(long)                                           \
                                          : (1 + (((sa)->sin_len - 1) | (sizeof(long) - 1)))))
#    endif

#endif

#ifdef __APPLE__
namespace {

    constexpr const char *ARP_TOOL_PATH = "/usr/sbin/arp";

    /**
     * @brief looks up the MAC address of @p ip_address in the kernel routing table.
     *
     * @return std::nullopt if there is no entry or only a placeholder address is reported.
     */
    auto read_out_mac_address_via_sysctl(const struct in_addr &ip_address)
        -> std::optional<ethernet_arp_parser::mac_bytes>
    {
        constexpr const uint8_t name_size_bytes = 6;

        int name[name_size_bytes] = {};
        name[0] = CTL_NET;
        name[1] = PF_ROUTE;
        name[2] = 0;
        name[3] = AF_INET;
        name[4] = NET_RT_FLAGS;
        name[5] = RTF_LLINFO;

        size_t buffer_size_bytes = 0;
        if (sysctl(name, name_size_bytes, NULL, &buffer_size_bytes, NULL, 0) == -1)
        {
            SPDLOG_LOGGER_DEBUG(KOMMPOT_LOGGER, "sysctl() failed to get size with error: {}.",
                ethernet_tools::get_last_error_code_as_string());
            return std::nullopt;
        }

        if (buffer_size_bytes == 0)
        {
            return std::nullopt;
        }

        std::vector<char> buffer(buffer_size_bytes);
        if (sysctl(name, name_size_bytes, buffer.data(), &buffer_size_bytes, NULL, 0) == -1)
        {
            SPDLOG_LOGGER_DEBUG(KOMMPOT_LOGGER, "sysctl() failed to get data with error: {}.",
                ethernet_tools::get_last_error_code_as_string());
            return std::nullopt;
        }

        char *next = buffer.data();
        char *end = buffer.data() + buffer_size_bytes;

        while (next < end)
        {
            struct rt_msghdr *rtm = (struct rt_msghdr *)next;
            if (rtm->rtm_msglen == 0)
            {
                break;
            }

            struct sockaddr_inarp *sin = (struct sockaddr_inarp *)(rtm + 1);
            struct sockaddr_dl *sdl = (struct sockaddr_dl *)((char *)sin + SA_SIZE(sin));

            if (sin->sin_addr.s_addr == ip_address.s_addr && sdl->sdl_alen >= 6)
            {
                ethernet_arp_parser::mac_bytes mac = {};
                std::memcpy(mac.data(), LLADDR(sdl), mac.size());
                if (ethernet_arp_parser::is_placeholder_mac(mac))
                {
                    return std::nullopt;
                }

                return mac;
            }

            next += rtm->rtm_msglen;
        }

        return std::nullopt;
    }

    /**
     * @brief looks up the MAC address of @p ip_address by running "/usr/sbin/arp -n <ip>".
     *
     * @attention the tool is started directly via posix_spawn() (no shell) with a fixed path, an
     * empty environment and @p ip_address being a canonical dotted IPv4 string from inet_ntop().
     */
    auto read_out_mac_address_via_arp_tool(const std::string &ip_address)
        -> std::optional<ethernet_arp_parser::mac_bytes>
    {
        int pipe_fds[2] = {-1, -1};
        if (pipe(pipe_fds) != 0)
        {
            SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER, "pipe() failed with error: {}.",
                ethernet_tools::get_last_error_code_as_string());
            return std::nullopt;
        }

        posix_spawn_file_actions_t file_actions;
        posix_spawn_file_actions_init(&file_actions);
        posix_spawn_file_actions_addclose(&file_actions, pipe_fds[0]);
        posix_spawn_file_actions_adddup2(&file_actions, pipe_fds[1], STDOUT_FILENO);
        posix_spawn_file_actions_addclose(&file_actions, pipe_fds[1]);
        posix_spawn_file_actions_addopen(&file_actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_addopen(&file_actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

        std::string tool_path = ARP_TOOL_PATH;
        std::string numeric_flag = "-n";
        std::string ip_argument = ip_address;
        char *arguments[] = {tool_path.data(), numeric_flag.data(), ip_argument.data(), nullptr};
        char *environment[] = {nullptr};

        pid_t pid = 0;
        const int spawn_result =
            posix_spawn(&pid, ARP_TOOL_PATH, &file_actions, nullptr, arguments, environment);
        posix_spawn_file_actions_destroy(&file_actions);
        close(pipe_fds[1]);

        if (spawn_result != 0)
        {
            close(pipe_fds[0]);
            SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER, "posix_spawn({}) failed with error: {} (code {}).",
                ARP_TOOL_PATH, ethernet_tools::get_error_code_as_string(spawn_result),
                spawn_result);
            return std::nullopt;
        }

        std::string output;
        char read_buffer[512];
        while (true)
        {
            const ssize_t bytes_read = read(pipe_fds[0], read_buffer, sizeof(read_buffer));
            if (bytes_read > 0)
            {
                output.append(read_buffer, static_cast<size_t>(bytes_read));
                continue;
            }

            if (bytes_read < 0 && errno == EINTR)
            {
                continue;
            }

            break;
        }
        close(pipe_fds[0]);

        int status = 0;
        while (waitpid(pid, &status, 0) == -1 && errno == EINTR) {}

        auto mac = ethernet_arp_parser::parse_bsd_arp_output(output, ip_address);
        if (!mac.has_value())
        {
            SPDLOG_LOGGER_DEBUG(KOMMPOT_LOGGER, "{} reported no resolved entry for {}: '{}'.",
                ARP_TOOL_PATH, ip_address, output);
        }

        return mac;
    }

} // namespace
#endif

ethernet_socket::ethernet_socket()
{
    SPDLOG_LOGGER_TRACE(
        KOMMPOT_LOGGER, "Socket {}: constructed object.", static_cast<void *>(this));
}

ethernet_socket::~ethernet_socket()
{
    if (is_connected())
    {
        if (!disconnect() && KOMMPOT_LOGGER != nullptr)
        {
            SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER, "Socket {} / {}: failed to disconnect!",
                static_cast<void *>(this), to_string());
        }
    }

    if (KOMMPOT_LOGGER == nullptr)
    {
        return;
    }

    SPDLOG_LOGGER_TRACE(KOMMPOT_LOGGER, "Socket {} / {}: destructed object.",
        static_cast<void *>(this), to_string());
}

auto ethernet_socket::initialize(const std::shared_ptr<ethernet_ip_address> ip_address,
    const uint16_t &port, const kommpot::ethernet_protocol_type &protocol) -> const bool
{
    if (!ethernet_context::instance().initialize())
    {
        return false;
    }

    m_protocol = protocol;
    m_ip_address = ip_address;
    m_port = port;

    if (dynamic_cast<ethernet_ipv4_address *>(m_ip_address.get()))
    {
        m_ip_family = AF_INET;
    }
    else if (dynamic_cast<ethernet_ipv6_address *>(m_ip_address.get()))
    {
        m_ip_family = AF_INET6;
    }
    else
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
            "Socket {}: Provided IP {} address is not IPv4 or IPv6.", static_cast<void *>(this),
            m_ip_address->to_string());
        return false;
    }

    /**
     * @todo add support for more protocols.
     */
    m_handle = socket(m_ip_family,
        (m_protocol == kommpot::ethernet_protocol_type::TCP) ? SOCK_STREAM : SOCK_DGRAM,
        (m_protocol == kommpot::ethernet_protocol_type::TCP) ? IPPROTO_TCP : IPPROTO_UDP);
    if (m_handle == ETH_INVALID_SOCKET)
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER, "Socket {} / {}: not created due to error: {}.",
            static_cast<void *>(this), to_string(),
            ethernet_tools::get_last_error_code_as_string());
        return false;
    }

    return true;
}

auto ethernet_socket::connect() -> const bool
{
    if (is_connected())
    {
        SPDLOG_LOGGER_DEBUG(KOMMPOT_LOGGER, "Socket {} / {}: already connected.",
            static_cast<void *>(this), to_string());
        return true;
    }

    sockaddr_in address = {};
    address.sin_family = m_ip_family;
    address.sin_port = htons(m_port);
    inet_pton(m_ip_family, m_ip_address->to_string().c_str(), &address.sin_addr);

    /**
     * @attention a blocking connect() ignores SO_SNDTIMEO and stalls for the OS-default timeout
     * (~21s on Windows) on unreachable hosts, which makes network scans hang. When a timeout is
     * configured we perform a non-blocking connect bounded by select().
     */
    if (m_timeout_msecs > 0 && !set_blocking(false))
    {
        close_socket();
        return false;
    }

    const auto result = ::connect(m_handle, (sockaddr *)&address, sizeof(address));
    if (result == ETH_SOCKET_ERROR)
    {
#ifdef _WIN32
        const bool is_in_progress = (WSAGetLastError() == WSAEWOULDBLOCK);
#else
        const bool is_in_progress = (errno == EINPROGRESS);
#endif
        if (m_timeout_msecs == 0 || !is_in_progress)
        {
            SPDLOG_LOGGER_DEBUG(KOMMPOT_LOGGER,
                "Socket {} / {}: failed to connect due to error: {}.", static_cast<void *>(this),
                to_string(), ethernet_tools::get_last_error_code_as_string());
            close_socket();
            return false;
        }

        fd_set write_set;
        FD_ZERO(&write_set);
        FD_SET(m_handle, &write_set);

        timeval timeout = {};
        timeout.tv_sec = m_timeout_msecs / 1000;
        timeout.tv_usec = (m_timeout_msecs % 1000) * 1000;

        const auto select_result =
            select(static_cast<int>(m_handle) + 1, nullptr, &write_set, nullptr, &timeout);
        if (select_result <= 0)
        {
            SPDLOG_LOGGER_TRACE(KOMMPOT_LOGGER, "Socket {} / {}: connect timed out.",
                static_cast<void *>(this), to_string());
            close_socket();
            return false;
        }

        int socket_error = 0;
#ifdef _WIN32
        int socket_error_size = sizeof(socket_error);
#else
        socklen_t socket_error_size = sizeof(socket_error);
#endif
        if (getsockopt(m_handle, SOL_SOCKET, SO_ERROR, (char *)&socket_error, &socket_error_size) ==
                ETH_SOCKET_ERROR ||
            socket_error != 0)
        {
            SPDLOG_LOGGER_TRACE(KOMMPOT_LOGGER, "Socket {} / {}: failed to connect.",
                static_cast<void *>(this), to_string());
            close_socket();
            return false;
        }
    }

    /**
     * @attention restore blocking mode so read()/write() honour SO_RCVTIMEO/SO_SNDTIMEO.
     */
    if (m_timeout_msecs > 0 && !set_blocking(true))
    {
        close_socket();
        return false;
    }

    if (!read_out_hostname(m_hostname))
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER, "Socket {} / {}: failed to read out hostname.",
            static_cast<void *>(this), to_string());
        close_socket();
        return false;
    }

    if (!read_out_mac_address(m_mac_address))
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER, "Socket {} / {}: failed to read out MAC address.",
            static_cast<void *>(this), to_string());
        close_socket();
        return false;
    }

    SPDLOG_LOGGER_DEBUG(KOMMPOT_LOGGER, "Socket {} / {}: connected successfully.",
        static_cast<void *>(this), to_string());

    m_is_connected = true;

    return true;
}

auto ethernet_socket::disconnect() -> const bool
{
    if (!is_connected())
    {
        SPDLOG_LOGGER_DEBUG(KOMMPOT_LOGGER, "Socket {} / {}: not connected.",
            static_cast<void *>(this), to_string());
        return true;
    }

    return close_socket();
}

auto ethernet_socket::is_connected() const -> const bool
{
    return m_handle != ETH_INVALID_SOCKET && m_is_connected;
}

auto ethernet_socket::read(void *data, size_t size_bytes) const -> const bool
{
    if (!is_connected())
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER, "Socket {} / {}: not connected.",
            static_cast<const void *>(this), to_string());
        return false;
    }

    if (data == nullptr)
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
            "Socket {} / {}: read() called with nullptr data pointer.",
            static_cast<const void *>(this), to_string());
        return false;
    }

    if (size_bytes == 0)
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER, "Socket {} / {}: read() called with zero size.",
            static_cast<const void *>(this), to_string());
        return false;
    }

    size_t bytes_received = 0;
    while (bytes_received < size_bytes)
    {
        const auto result = recv(
            m_handle, static_cast<char *>(data) + bytes_received, size_bytes - bytes_received, 0);
        if (result == ETH_SOCKET_ERROR)
        {
            SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
                "Socket {} / {}: failed to read data due to error: {}.",
                static_cast<const void *>(this), to_string(),
                ethernet_tools::get_last_error_code_as_string());
            return false;
        }
        else if (result == 0)
        {
            SPDLOG_LOGGER_DEBUG(KOMMPOT_LOGGER, "Socket {} / {}: connection closed by peer.",
                static_cast<const void *>(this), to_string());
            return false;
        }

        bytes_received += result;
    }

    return true;
}

auto ethernet_socket::write(void *data, size_t size_bytes) const -> const bool
{
    if (!is_connected())
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER, "Socket {} / {}: not connected.",
            static_cast<const void *>(this), to_string());
        return false;
    }

    if (data == nullptr)
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
            "Socket {} / {}: write() called with nullptr data pointer.",
            static_cast<const void *>(this), to_string());
        return false;
    }

    if (size_bytes == 0)
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER, "Socket {} / {}: write() called with zero size.",
            static_cast<const void *>(this), to_string());
        return false;
    }

    size_t bytes_sent = 0;
    while (bytes_sent < size_bytes)
    {
        const auto result = send(
            m_handle, static_cast<const char *>(data) + bytes_sent, size_bytes - bytes_sent, 0);
        if (result == ETH_SOCKET_ERROR)
        {
            SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
                "Socket {} / {}: failed to write data due to error: {}.",
                static_cast<const void *>(this), to_string(),
                ethernet_tools::get_last_error_code_as_string());
            return false;
        }

        bytes_sent += result;
    }

    return true;
}

auto ethernet_socket::set_timeout(const uint32_t &timeout_msecs) -> const bool
{
    m_timeout_msecs = timeout_msecs;

    /**
     * @attention please note the difference between Windows and *nix OSes here.
     */
#ifdef _WIN32
    const DWORD timeout = timeout_msecs;
#else
    struct timeval timeout = {};
    timeout.tv_sec = timeout_msecs / 1000;
    timeout.tv_usec = (timeout_msecs % 1000) * 1000;
#endif

    auto result = setsockopt(m_handle, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
    if (result == ETH_SOCKET_ERROR)
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
            "Socket {} / {}: setsockopt(SO_RCVTIMEO) failed with error: {}.",
            static_cast<void *>(this), to_string(),
            ethernet_tools::get_last_error_code_as_string());
        return false;
    }

    result = setsockopt(m_handle, SOL_SOCKET, SO_SNDTIMEO, (char *)&timeout, sizeof(timeout));
    if (result == ETH_SOCKET_ERROR)
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
            "Socket {} / {}: setsockopt(SO_SNDTIMEO) failed with error: {}.",
            static_cast<void *>(this), to_string(),
            ethernet_tools::get_last_error_code_as_string());
        return false;
    }

    return true;
}

auto ethernet_socket::hostname() const -> const std::string
{
    return m_hostname;
}

auto ethernet_socket::mac_address() const -> const ethernet_mac_address
{
    return m_mac_address;
}

auto ethernet_socket::native_handle() const -> void *
{
    return (void *)(&m_handle);
}

auto ethernet_socket::to_string() const -> const std::string
{
    return fmt::format("{}:{} ({})", m_ip_address ? m_ip_address->to_string() : "NULL", m_port,
        kommpot::ethernet_protocol_type_to_string(m_protocol));
}

auto ethernet_socket::close_socket() -> const bool
{
    /**
     * @attention please note the difference between Windows and *nix OSes here.
     */
#ifdef _WIN32
    const auto result = closesocket(m_handle);
#else
    const auto result = close(m_handle);
#endif

    if (result == ETH_SOCKET_ERROR)
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
            "Socket {} / {}: failed to disconnect due to error: {}.", static_cast<void *>(this),
            to_string(), ethernet_tools::get_last_error_code_as_string());
        return false;
    }

    m_handle = ETH_INVALID_SOCKET;
    m_is_connected = false;

    SPDLOG_LOGGER_DEBUG(KOMMPOT_LOGGER, "Socket {} / {}: disconnected successfully.",
        static_cast<void *>(this), to_string());

    return true;
}

auto ethernet_socket::set_blocking(const bool blocking) -> const bool
{
#ifdef _WIN32
    u_long mode = blocking ? 0 : 1;
    if (ioctlsocket(m_handle, FIONBIO, &mode) != 0)
#else
    int flags = fcntl(m_handle, F_GETFL, 0);
    if (flags == -1)
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER, "Socket {} / {}: fcntl(F_GETFL) failed with error: {}.",
            static_cast<void *>(this), to_string(),
            ethernet_tools::get_last_error_code_as_string());
        return false;
    }

    flags = blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK);
    if (fcntl(m_handle, F_SETFL, flags) == -1)
#endif
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
            "Socket {} / {}: failed to change the blocking mode due to error: {}.",
            static_cast<void *>(this), to_string(),
            ethernet_tools::get_last_error_code_as_string());
        return false;
    }

    return true;
}

auto ethernet_socket::read_out_hostname(std::string &hostname) -> const bool
{
    char host_buffer[NI_MAXHOST] = {0};
    char service_buffer[NI_MAXSERV] = {0};

    sockaddr_storage peer_address = {};
    socklen_t address_length_bytes = sizeof(peer_address);

    int32_t result = getpeername(m_handle, (sockaddr *)&peer_address, &address_length_bytes);
    if (result == ETH_SOCKET_ERROR)
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER, "Socket {} / {}: getpeername() failed with error: {}.",
            static_cast<void *>(this), to_string(),
            ethernet_tools::get_last_error_code_as_string());
        return false;
    }

    /**
     * @attention getnameinfo() has its own error codes that are different to standard socket ones.
     */
    result = getnameinfo((sockaddr *)&peer_address, address_length_bytes, host_buffer,
        sizeof(host_buffer), service_buffer, sizeof(service_buffer), 0);
    if (result != 0)
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
            "Socket {} / {}: getnameinfo() failed with error {} (code {}).",
            static_cast<void *>(this), to_string(), gai_strerror(result), result);
    }

    hostname = host_buffer;

    return true;
}

auto ethernet_socket::read_out_mac_address(ethernet_mac_address &mac_address) -> const bool
{
#ifdef _WIN32

    IPAddr connected_ip_address = {};

    int result = InetPton(m_ip_family, m_ip_address->to_string().c_str(), &connected_ip_address);
    if (result != 1)
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER, "Socket {} / {}: InetPton() failed with error: {}.",
            static_cast<void *>(this), to_string(),
            ethernet_tools::get_last_error_code_as_string());
        return false;
    }

    BYTE mac_address_bytes[6] = {0};
    ULONG mac_address_length = 6;

    result = SendARP(connected_ip_address, 0, mac_address_bytes, &mac_address_length);
    if (result != NO_ERROR)
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
            "Socket {} / {}: SendARP() failed with error: {} (code {}).", static_cast<void *>(this),
            to_string(), ethernet_tools::get_error_code_as_string(result), result);
        return false;
    }

    auto mac_address_opt =
        ethernet_address_factory::from_array(mac_address_bytes, sizeof(mac_address_bytes));
    if (!mac_address_opt.has_value())
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
            "Socket {} / {}: failed to convert MAC address from byte array.",
            static_cast<void *>(this), to_string());
        return false;
    }

    mac_address = *mac_address_opt;

    return true;

#elif defined __linux__

    const std::string target_ip = m_ip_address->to_string();

    /**
     * @attention Linux exposes the resolved ARP cache via /proc/net/arp, which maps peer IP
     * addresses to their MAC addresses. The entry only exists after the kernel has resolved the
     * peer, which is the case once the socket is connected.
     */
    std::ifstream arp_table("/proc/net/arp");
    if (!arp_table.is_open())
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER, "Socket {} / {}: failed to open /proc/net/arp.",
            static_cast<void *>(this), to_string());
        return false;
    }

    std::string line;
    // Skip the header line.
    std::getline(arp_table, line);

    while (std::getline(arp_table, line))
    {
        std::istringstream stream(line);
        std::string ip_address;
        std::string hardware_type;
        std::string flags;
        std::string mac_string;
        if (!(stream >> ip_address >> hardware_type >> flags >> mac_string))
        {
            continue;
        }

        if (ip_address != target_ip)
        {
            continue;
        }

        uint8_t mac_address_bytes[6] = {0};
        if (std::sscanf(mac_string.c_str(), "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx", &mac_address_bytes[0],
                &mac_address_bytes[1], &mac_address_bytes[2], &mac_address_bytes[3],
                &mac_address_bytes[4], &mac_address_bytes[5]) != 6)
        {
            SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
                "Socket {} / {}: failed to parse MAC address '{}' from /proc/net/arp.",
                static_cast<void *>(this), to_string(), mac_string);
            return false;
        }

        auto mac_address_opt =
            ethernet_address_factory::from_array(mac_address_bytes, sizeof(mac_address_bytes));
        if (!mac_address_opt.has_value())
        {
            SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
                "Socket {} / {}: failed to convert MAC address from byte array.",
                static_cast<void *>(this), to_string());
            return false;
        }

        mac_address = *mac_address_opt;

        return true;
    }

    SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
        "Socket {} / {}: no matching MAC address found in /proc/net/arp.",
        static_cast<void *>(this), to_string());
    return false;

#elif defined __APPLE__

    struct in_addr ip_address = {};
    if (inet_pton(AF_INET, m_ip_address->to_string().c_str(), &ip_address) != 1)
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
            "Socket {} / {}: inet_pton() failed to convert IP address.", static_cast<void *>(this),
            to_string());
        return false;
    }

    /**
     * @attention normalize the address via inet_ntop() so that only a canonical dotted IPv4 string
     * is ever passed to the arp tool below.
     */
    char ip_address_buffer[INET_ADDRSTRLEN] = {};
    if (inet_ntop(AF_INET, &ip_address, ip_address_buffer, sizeof(ip_address_buffer)) == nullptr)
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
            "Socket {} / {}: inet_ntop() failed to convert IP address.", static_cast<void *>(this),
            to_string());
        return false;
    }
    const std::string ip_address_string = ip_address_buffer;

    std::optional<ethernet_arp_parser::mac_bytes> mac_bytes =
        read_out_mac_address_via_sysctl(ip_address);
    if (!mac_bytes.has_value())
    {
        /**
         * @attention since macOS 27 the routing table returns no ARP entries (or only the
         * 02:00:00:00:00:00 placeholder) to third-party processes, even with Local Network access
         * granted. The platform arp tool still sees real addresses, so fall back to it.
         */
        SPDLOG_LOGGER_DEBUG(KOMMPOT_LOGGER,
            "Socket {} / {}: no MAC address in routing table, falling back to {}.",
            static_cast<void *>(this), to_string(), ARP_TOOL_PATH);
        mac_bytes = read_out_mac_address_via_arp_tool(ip_address_string);
    }

    if (!mac_bytes.has_value())
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER, "Socket {} / {}: no resolved ARP entry found for {}.",
            static_cast<void *>(this), to_string(), ip_address_string);
        return false;
    }

    auto mac_address_opt =
        ethernet_address_factory::from_array(mac_bytes->data(), mac_bytes->size());
    if (!mac_address_opt.has_value())
    {
        SPDLOG_LOGGER_ERROR(KOMMPOT_LOGGER,
            "Socket {} / {}: failed to convert MAC address from byte array.",
            static_cast<void *>(this), to_string());
        return false;
    }

    mac_address = *mac_address_opt;

    return true;
#endif
}
