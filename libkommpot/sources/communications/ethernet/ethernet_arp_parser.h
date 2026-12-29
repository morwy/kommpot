#ifndef ETHERNET_ARP_PARSER_H
#define ETHERNET_ARP_PARSER_H

#pragma once

#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>

/**
 * @brief helpers for interpreting ARP lookups that are platform-independent and can be unit-tested.
 */
namespace ethernet_arp_parser {

    using mac_bytes = std::array<uint8_t, 6>;

    /**
     * @brief checks whether a MAC address is a placeholder instead of a real hardware address.
     *
     * @attention macOS hides real ARP MAC addresses from third-party processes and reports
     * 02:00:00:00:00:00 instead; an all-zero address means the entry is not resolved.
     */
    [[nodiscard]] inline auto is_placeholder_mac(const mac_bytes &mac) -> bool
    {
        const bool rest_is_zero =
            mac[1] == 0 && mac[2] == 0 && mac[3] == 0 && mac[4] == 0 && mac[5] == 0;
        return rest_is_zero && (mac[0] == 0x00 || mac[0] == 0x02);
    }

    /**
     * @brief parses a MAC address written as six colon-separated hexadecimal octets of one or two
     * digits each (e.g. "88:b6:27:1:a5:7e", the way BSD arp prints them).
     */
    [[nodiscard]] inline auto parse_mac(const std::string &text) -> std::optional<mac_bytes>
    {
        mac_bytes result = {};
        size_t octet_index = 0;
        size_t position = 0;

        while (true)
        {
            if (octet_index >= result.size())
            {
                return std::nullopt;
            }

            size_t digits = 0;
            uint32_t value = 0;
            while (
                position < text.size() && std::isxdigit(static_cast<unsigned char>(text[position])))
            {
                const char c =
                    static_cast<char>(std::tolower(static_cast<unsigned char>(text[position])));
                value = value * 16 + static_cast<uint32_t>(c >= 'a' ? c - 'a' + 10 : c - '0');
                ++digits;
                ++position;
            }

            if (digits == 0 || digits > 2)
            {
                return std::nullopt;
            }

            result[octet_index++] = static_cast<uint8_t>(value);

            if (position == text.size())
            {
                break;
            }

            if (text[position] != ':')
            {
                return std::nullopt;
            }
            ++position;
        }

        if (octet_index != result.size())
        {
            return std::nullopt;
        }

        return result;
    }

    /**
     * @brief extracts the MAC address of @p ip_address from the output of "arp -n <ip>" on
     * BSD/macOS, e.g. "? (192.168.50.166) at 88:b6:27:1:a5:7e on en0 ifscope [ethernet]".
     *
     * @return std::nullopt if the output has no resolved entry for @p ip_address (e.g. "no entry",
     * "(incomplete)") or the entry holds a placeholder address.
     */
    [[nodiscard]] inline auto parse_bsd_arp_output(
        const std::string &output, const std::string &ip_address) -> std::optional<mac_bytes>
    {
        const std::string expected_ip_token = "(" + ip_address + ")";

        std::istringstream lines(output);
        std::string line;
        while (std::getline(lines, line))
        {
            std::istringstream tokens(line);
            std::string token;
            bool is_ip_matched = false;
            bool is_at_seen = false;
            while (tokens >> token)
            {
                if (!is_ip_matched)
                {
                    is_ip_matched = token == expected_ip_token;
                    continue;
                }

                if (!is_at_seen)
                {
                    if (token != "at")
                    {
                        break;
                    }
                    is_at_seen = true;
                    continue;
                }

                auto mac = parse_mac(token);
                if (!mac.has_value() || is_placeholder_mac(*mac))
                {
                    break;
                }

                return mac;
            }
        }

        return std::nullopt;
    }

} // namespace ethernet_arp_parser

#endif // ETHERNET_ARP_PARSER_H
