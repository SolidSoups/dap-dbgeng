#include <gtest/gtest.h>

#include "dap/dap_server.h"

namespace
{
TEST(FrameMessage, PrependsContentLengthHeader)
{
    const nlohmann::json message = {{"type", "event"}, {"event", "initialized"}};

    const std::string framed = dap_dbgeng::frame_message(message);
    const std::string body = message.dump();

    EXPECT_EQ(framed, "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
}

TEST(FrameMessage, BodyIsValidJsonRoundTrip)
{
    const nlohmann::json message = {{"seq", 1}, {"type", "request"}, {"command", "initialize"}};

    const std::string framed = dap_dbgeng::frame_message(message);
    const auto separator = framed.find("\r\n\r\n");
    ASSERT_NE(separator, std::string::npos);

    const std::string body = framed.substr(separator + 4);
    EXPECT_EQ(nlohmann::json::parse(body), message);
}

// A Windows-1252 "ø" is the lone byte 0xF8, which isn't UTF-8. Framing it threw on the writer thread and ended
// the adapter; it must come out as U+FFFD instead
TEST(FrameMessage, ReplacesInvalidUtf8InsteadOfThrowing)
{
    const nlohmann::json message = {{"type", "event"}, {"event", "output"}, {"body", {{"output", "H\xF8jttalere"}}}};

    std::string framed;
    ASSERT_NO_THROW(framed = dap_dbgeng::frame_message(message));
    const auto separator = framed.find("\r\n\r\n");
    ASSERT_NE(separator, std::string::npos);

    const nlohmann::json body = nlohmann::json::parse(framed.substr(separator + 4));
    EXPECT_EQ(body["body"]["output"].get<std::string>(), std::string("H\xEF\xBF\xBDjttalere"));
}
} // namespace
