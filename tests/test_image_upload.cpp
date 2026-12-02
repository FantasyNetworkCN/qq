// Exercise the actual private upload framing and message builders.
#include "../src/protocol/qqwtlogin.cpp"

#include <iostream>
#include <stdexcept>

namespace {
using namespace qq::wtlogin;

void require(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}

void testUploadSignature()
{
    PreparedImageUpload image;
    image.data = {1, 2, 3, 4};
    image.fileMd5 = digest(image.data, EVP_md5());
    image.endpoint.ticket = {7, 8};
    image.a2 = {9, 10, 11};
    image.uin = 123;
    image.appId = 456;
    image.extend = {0x08, 1};
    for (const bool group : {false, true}) {
        image.group = group;
        const auto request = buildHighwayChunk(image, 1, 2, 3);
        require(request.front() == 0x28 && request.back() == 0x29,
                "invalid highway frame markers");
        const std::size_t headLength = (static_cast<std::size_t>(request[1]) << 24)
            | (static_cast<std::size_t>(request[2]) << 16)
            | (static_cast<std::size_t>(request[3]) << 8) | request[4];
        require(headLength + 12 == request.size(), "invalid highway frame length");
        const Bytes head(request.begin() + 9, request.begin() + 9 + headLength);
        require(readProtoUIntAt(head, std::array{1, 8}) == (group ? 1004 : 1003),
                "incorrect image highway command");
        require(readProtoUIntAt(head, std::array{2, 3}) == 1
                    && readProtoUIntAt(head, std::array{2, 4}) == 2,
                "incorrect chunk range");
        require(readProtoUIntAt(head, std::array{5, 1}) == 8
                    && readProtoStringAt(head, std::array{5, 2})
                        == std::string(image.a2.begin(), image.a2.end())
                    && readProtoUIntAt(head, std::array{5, 3}) == image.appId,
                "highway login signature missing or incorrect");
        require(Bytes(request.end() - 3, request.end() - 1) == Bytes({2, 3}),
                "incorrect chunk payload");
    }
}

void testImageElements()
{
    const UploadedImage image{{8, 1}, {16, 1}};
    for (const bool group : {false, true}) {
        for (const bool batch : {false, true}) {
            const auto request = batch
                ? buildSendBatchPayload(1, "uid", "text", {image}, 1, 2, group)
                : buildSendImagePayload(1, "uid", image, 1, 2, group);
            const auto body = readProtoStringAt(request, std::array{3, 1});
            const auto elements = readProtoMessages(Bytes(body.begin(), body.end()), 2);
            const std::size_t index = batch ? 1 : 0;
            require(elements.size() == index + 2, "incorrect image element count");
            const auto compat = parseProtoFields(elements[index]);
            const auto modern = parseProtoFields(elements[index + 1]);
            require(compat.size() == 1 && compat[0].number == (group ? 8 : 4),
                    "legacy image must occupy its own element");
            require(modern.size() == 1 && modern[0].number == 53,
                    "modern image must occupy its own element");
            require(readProtoUIntAt(elements[index + 1], std::array{53, 1}) == 48
                        && readProtoUIntAt(elements[index + 1], std::array{53, 3})
                            == (group ? 20 : 10),
                    "incorrect image service or business type");
        }
    }
}

void testBatchMentions()
{
    const UploadedImage image{{8, 1}, {16, 1}};
    const std::vector<qq::MentionTarget> mentions{
        {123456, "u_member", "小明"}, {0, "", "全体成员"}};
    for (const auto &caption : {
             std::string("@小明 看图片"),
             std::string("@全体成员 看图片"),
         }) {
        const auto request = buildSendBatchPayload(
            1, "", caption, {image, image}, 1, 2, true,
            std::nullopt, mentions);
        const auto richText = readProtoStringAt(request, std::array{3, 1});
        const auto elements = readProtoMessages(
            Bytes(richText.begin(), richText.end()), 2);
        require(elements.size() == 6,
                "mentions and multiple images must share one message body");
        const auto at = parseProtoFields(elements.front());
        require(at.size() == 1 && at.front().number == 1,
                "batch mention must be nested inside Elem.Text");
        require(readProtoStringAt(elements.front(), std::array{1, 1})
                    == (caption.starts_with("@小明") ? "@小明" : "@全体成员"),
                "batch mention text missing");
        require(readProtoUIntAt(elements.front(), std::array{1, 12, 3})
                    == (caption.starts_with("@小明") ? 2 : 1),
                "batch mention type missing");
        require(readProtoUIntAt(elements[3], std::array{53, 1}) == 48
                    && readProtoUIntAt(elements[5], std::array{53, 1}) == 48,
                "batch mentions must preserve both image elements");
    }
}
}

int main()
{
    try {
        testUploadSignature();
        testImageElements();
        testBatchMentions();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
