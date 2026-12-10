#include "pulsebench/http_client.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>

using namespace pulsebench;
using namespace std::string_view_literals;

namespace {
constexpr auto kFixed = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nabcde"sv;
constexpr auto kChunked = "HTTP/1.1 200\r\nTransfer-Encoding: chunked\r\n\r\n"
                          "2;ext=1\r\nab\r\n3\r\ncde\r\n0\r\nX-Trailer: value\r\n\r\n"sv;
}

TEST(HttpParser, StatusAndBodyRules) {
    struct Case { std::string_view wire; int status; std::uint64_t body; };
    const Case cases[] = {
        {kFixed, 200, 5},
        {"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n", 404, 0},
        {"HTTP/1.1 503 Service Unavailable\r\nContent-Length: 1\r\n\r\nx", 503, 1},
        {"HTTP/1.1 100 Continue\r\n\r\n", 100, 0},
        {"HTTP/1.1 204 No Content\r\n\r\n", 204, 0},
        {"HTTP/1.1 304 Not Modified\r\nContent-Length: 10\r\n\r\n", 304, 0},
        {"HTTP/1.1 200\r\nContent-Length: 01\r\nContent-Length: 1\r\n\r\nx", 200, 1},
    };
    HttpResponseParser parser;
    for (const auto& test : cases) {
        SCOPED_TRACE(test.wire);
        std::size_t consumed = 0;
        ASSERT_EQ(parser.feed(test.wire, consumed), ParseStatus::Complete) << parser.error_message();
        EXPECT_EQ(consumed, test.wire.size());
        EXPECT_EQ(parser.response().status_code, test.status);
        EXPECT_EQ(parser.response().body_bytes, test.body);
        parser.reset();
    }
}

TEST(HttpParser, FixedAndChunkedFragmentation) {
    HttpResponseParser parser;
    for (const auto wire : {kFixed, kChunked}) {
        for (std::size_t step : {1U, 3U}) {
            for (std::size_t offset = 0; offset < wire.size();) {
                const auto segment = wire.substr(offset, step);
                std::size_t consumed = 0;
                const auto status = parser.feed(segment, consumed);
                ASSERT_EQ(consumed, segment.size());
                offset += consumed;
                EXPECT_EQ(status, offset == wire.size() ? ParseStatus::Complete : ParseStatus::NeedMoreData);
            }
            EXPECT_EQ(parser.response().content_length, 5U);
            EXPECT_EQ(parser.response().body_bytes, 5U);
            EXPECT_EQ(parser.response().chunked, wire == kChunked);
            parser.reset();
        }
    }
}

TEST(HttpParser, StopsExactlyAtEachResponseBoundary) {
    const std::array responses{kFixed, kChunked, "HTTP/1.1 204\r\n\r\n"sv};
    std::string coalesced;
    for (const auto item : responses) coalesced += item;
    std::string_view remaining = coalesced;
    HttpResponseParser parser;
    for (const auto item : responses) {
        std::size_t consumed = 0;
        ASSERT_EQ(parser.feed(remaining, consumed), ParseStatus::Complete);
        ASSERT_EQ(consumed, item.size());
        remaining.remove_prefix(consumed);
        EXPECT_EQ(parser.feed(remaining, consumed), ParseStatus::Complete);
        EXPECT_EQ(consumed, 0U);
        parser.reset();
    }
    EXPECT_TRUE(remaining.empty());
}

TEST(HttpParser, KeepAliveVersionsAndConnectionTokens) {
    const std::pair<std::string_view, bool> cases[] = {
        {"HTTP/1.1 200\r\nContent-Length: 0\r\n\r\n", true},
        {"HTTP/1.1 200\r\nContent-Length: 0\r\nConnection: xclose\r\n\r\n", true},
        {"HTTP/1.1 200\r\ncOnTeNt-LeNgTh: 0\r\ncOnNeCtIoN: upgrade, CLOSE \t\r\n\r\n", false},
        {"HTTP/1.0 200\r\nContent-Length: 0\r\n\r\n", false},
        {"HTTP/1.0 200\r\nContent-Length: 0\r\nConnection: Keep-Alive\r\n\r\n", true},
        {"HTTP/1.0 200\r\nContent-Length: 0\r\nConnection: keep-alive\r\nConnection: close\r\n\r\n", false},
    };
    for (const auto& [wire, keep] : cases) {
        HttpResponseParser parser;
        std::size_t consumed = 0;
        ASSERT_EQ(parser.feed(wire, consumed), ParseStatus::Complete);
        EXPECT_EQ(parser.response().keep_alive, keep);
    }
}

TEST(HttpParser, RejectsMalformedOrAmbiguousFrames) {
    const std::string_view cases[] = {
        "HTTP/2 200\r\n\r\n", "HTTP/1.1 20\r\n\r\n", "HTTP/1.1 2000\r\n\r\n", "HTTP/1.1 999\r\n\r\n",
        "HTTP/1.1 099\r\n\r\n", "HTTP/1.1 2a0\r\n\r\n", "HTTP/1.1 200\n\n", "HTTP/1.1 200\rX",
        "HTTP/1.1 200\r\nContent-Length 0\r\n\r\n", "HTTP/1.1 200\r\nContent-Length : 0\r\n\r\n",
        "HTTP/1.1 200\r\n content-length: 0\r\n\r\n", "HTTP/1.1 200\r\nX: a\0b\r\n\r\n"sv,
        "HTTP/1.1 200\r\n\r\n", "HTTP/1.0 200\r\n\r\n",
        "HTTP/1.1 200\r\nContent-Length: 0\r\nTransfer-Encoding: chunked\r\n\r\n",
        "HTTP/1.1 200\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\n",
        "HTTP/1.1 200\r\nContent-Length: -1\r\n\r\n", "HTTP/1.1 200\r\nContent-Length: +1\r\n\r\n",
        "HTTP/1.1 200\r\nContent-Length: 1,1\r\n\r\n", "HTTP/1.1 200\r\nContent-Length: 18446744073709551616\r\n\r\n",
        "HTTP/1.1 200\r\nTransfer-Encoding: gzip, chunked\r\n\r\n",
        "HTTP/1.1 200\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n",
        "HTTP/1.1 200\r\nTransfer-Encoding: chunked\r\n\r\nZ\r\n",
        "HTTP/1.1 200\r\nTransfer-Encoding: chunked\r\n\r\n10000000000000000\r\n",
        "HTTP/1.1 200\r\nTransfer-Encoding: chunked\r\n\r\n1\r\naX",
        "HTTP/1.1 200\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nBadTrailer\r\n\r\n",
        "HTTP/1.1 200\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nContent-Length: 2\r\n\r\n",
    };
    HttpResponseParser parser;
    for (const auto wire : cases) {
        SCOPED_TRACE(wire);
        std::size_t consumed = 0;
        EXPECT_EQ(parser.feed(wire, consumed), ParseStatus::Error);
        EXPECT_FALSE(parser.error_message().empty());
        EXPECT_EQ(parser.feed(kFixed, consumed), ParseStatus::Error);
        EXPECT_EQ(consumed, 0U);
        parser.reset();
    }
}

TEST(HttpParser, HeaderChunkMetadataAndBodyLimits) {
    std::size_t consumed = 0;
    HttpResponseParser header(16);
    EXPECT_EQ(header.feed(kFixed, consumed), ParseStatus::Error);
    EXPECT_EQ(consumed, 17U);
    HttpResponseParser exact(kFixed.size() - 5, 5);
    EXPECT_EQ(exact.feed(kFixed, consumed), ParseStatus::Complete);
    HttpResponseParser body(64, 4);
    EXPECT_EQ(body.feed(kFixed, consumed), ParseStatus::Error);
    body.reset();
    EXPECT_EQ(body.feed(kChunked, consumed), ParseStatus::Error); // Cumulative chunk bytes exceed the limit.
    body.reset();
    EXPECT_EQ(body.feed("HTTP/1.1 200\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nX: " + std::string(64, 'a'), consumed),
              ParseStatus::Error);
}
