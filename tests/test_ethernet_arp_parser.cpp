// clazy:skip
// NOLINTBEGIN

#include <communications/ethernet/ethernet_arp_parser.h>

#include <gtest/gtest.h>

using namespace ethernet_arp_parser;

TEST(ethernet_arp_parser_test, parse_mac_accepts_single_digit_octets)
{
    const auto mac = parse_mac("88:b6:27:1:a5:7e");
    ASSERT_TRUE(mac.has_value());
    EXPECT_EQ(*mac, (mac_bytes{0x88, 0xb6, 0x27, 0x01, 0xa5, 0x7e}));
}

TEST(ethernet_arp_parser_test, parse_mac_accepts_uppercase_and_two_digit_octets)
{
    const auto mac = parse_mac("0A:1B:2C:3D:4E:5F");
    ASSERT_TRUE(mac.has_value());
    EXPECT_EQ(*mac, (mac_bytes{0x0a, 0x1b, 0x2c, 0x3d, 0x4e, 0x5f}));
}

TEST(ethernet_arp_parser_test, parse_mac_rejects_malformed_input)
{
    EXPECT_FALSE(parse_mac("").has_value());
    EXPECT_FALSE(parse_mac("(incomplete)").has_value());
    EXPECT_FALSE(parse_mac("88:b6:27:1:a5").has_value());
    EXPECT_FALSE(parse_mac("88:b6:27:1:a5:7e:00").has_value());
    EXPECT_FALSE(parse_mac("88:b6:27::a5:7e").has_value());
    EXPECT_FALSE(parse_mac("88:b6:27:123:a5:7e").has_value());
    EXPECT_FALSE(parse_mac("88:b6:27:1:a5:7g").has_value());
    EXPECT_FALSE(parse_mac("88-b6-27-01-a5-7e").has_value());
    EXPECT_FALSE(parse_mac("88:b6:27:1:a5:7e:").has_value());
}

TEST(ethernet_arp_parser_test, is_placeholder_mac_detects_hidden_addresses)
{
    EXPECT_TRUE(is_placeholder_mac({0x00, 0x00, 0x00, 0x00, 0x00, 0x00}));
    EXPECT_TRUE(is_placeholder_mac({0x02, 0x00, 0x00, 0x00, 0x00, 0x00}));
    EXPECT_FALSE(is_placeholder_mac({0x88, 0xb6, 0x27, 0x01, 0xa5, 0x7e}));
    EXPECT_FALSE(is_placeholder_mac({0x02, 0x00, 0x00, 0x00, 0x00, 0x01}));
}

TEST(ethernet_arp_parser_test, parse_bsd_arp_output_reads_resolved_entry)
{
    const auto mac = parse_bsd_arp_output(
        "? (192.168.50.166) at 88:b6:27:1:a5:7e on en0 ifscope [ethernet]\n", "192.168.50.166");
    ASSERT_TRUE(mac.has_value());
    EXPECT_EQ(*mac, (mac_bytes{0x88, 0xb6, 0x27, 0x01, 0xa5, 0x7e}));
}

TEST(ethernet_arp_parser_test, parse_bsd_arp_output_reads_entry_with_hostname)
{
    const auto mac = parse_bsd_arp_output(
        "router.lan (192.168.50.1) at 4:d9:f5:c:0:1 on en0 ifscope [ethernet]", "192.168.50.1");
    ASSERT_TRUE(mac.has_value());
    EXPECT_EQ(*mac, (mac_bytes{0x04, 0xd9, 0xf5, 0x0c, 0x00, 0x01}));
}

TEST(ethernet_arp_parser_test, parse_bsd_arp_output_rejects_incomplete_entry)
{
    EXPECT_FALSE(parse_bsd_arp_output(
        "? (192.168.50.166) at (incomplete) on en0 ifscope [ethernet]", "192.168.50.166")
            .has_value());
}

TEST(ethernet_arp_parser_test, parse_bsd_arp_output_rejects_missing_entry)
{
    EXPECT_FALSE(
        parse_bsd_arp_output("192.168.50.167 (192.168.50.167) -- no entry", "192.168.50.167")
            .has_value());
    EXPECT_FALSE(parse_bsd_arp_output("", "192.168.50.166").has_value());
}

TEST(ethernet_arp_parser_test, parse_bsd_arp_output_rejects_placeholder_entries)
{
    EXPECT_FALSE(parse_bsd_arp_output(
        "? (192.168.50.166) at 2:0:0:0:0:0 on en0 ifscope [ethernet]", "192.168.50.166")
            .has_value());
    EXPECT_FALSE(parse_bsd_arp_output(
        "? (192.168.50.166) at 0:0:0:0:0:0 on en0 ifscope [ethernet]", "192.168.50.166")
            .has_value());
}

TEST(ethernet_arp_parser_test, parse_bsd_arp_output_ignores_other_hosts)
{
    EXPECT_FALSE(parse_bsd_arp_output(
        "? (192.168.50.16) at 88:b6:27:1:a5:7e on en0 ifscope [ethernet]", "192.168.50.166")
            .has_value());

    const auto mac =
        parse_bsd_arp_output("? (192.168.50.16) at 11:22:33:44:55:66 on en0 ifscope [ethernet]\n"
                             "? (192.168.50.166) at 88:b6:27:1:a5:7e on en0 ifscope [ethernet]\n",
            "192.168.50.166");
    ASSERT_TRUE(mac.has_value());
    EXPECT_EQ(*mac, (mac_bytes{0x88, 0xb6, 0x27, 0x01, 0xa5, 0x7e}));
}

// NOLINTEND
