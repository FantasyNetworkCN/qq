// Exercise the actual private upload framing and message builders.
#include "../src/protocol/qqwtlogin.cpp"

#include <iostream>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <unistd.h>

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

void testFileHashing()
{
    std::string pattern =
        (std::filesystem::temp_directory_path() / "qq-file-upload-XXXXXX")
            .string();
    std::vector<char> mutablePath(pattern.begin(), pattern.end());
    mutablePath.push_back('\0');
    const int descriptor = ::mkstemp(mutablePath.data());
    require(descriptor >= 0, "could not create temporary file upload fixture");
    const std::string path(mutablePath.data());
    const Bytes contents{'f', 'i', 'l', 'e', '-', 'd', 'a', 't', 'a'};
    const auto written = ::write(descriptor, contents.data(), contents.size());
    ::close(descriptor);
    require(written == static_cast<ssize_t>(contents.size()),
            "could not write temporary file upload fixture");

    const auto file = hashUploadFile(path);
    std::filesystem::remove(path);
    require(file.name.starts_with("qq-file-upload-")
                && file.size == contents.size()
                && file.md5 == digest(contents, EVP_md5())
                && file.sha1 == digest(contents, EVP_sha1())
                && file.md5First10MiB == digest(contents, EVP_md5()),
            "streamed file metadata or digests are incorrect");
    bool missingFileRejected = false;
    try {
        hashUploadFile(path);
    } catch (const std::exception &) {
        missingFileRejected = true;
    }
    require(missingFileRejected,
            "missing file must fail before starting an upload");
}

void testLoopbackUpload()
{
    const char *fixture = std::getenv("QQ_UPLOAD_FIXTURE");
    const char *port = std::getenv("QQ_UPLOAD_TEST_PORT");
    if (!fixture || !port) return;
    auto file = hashUploadFile(fixture);
    file.host = "127.0.0.1";
    file.port = static_cast<std::uint16_t>(std::stoi(port));
    file.selfUin = 123;
    file.group = std::getenv("QQ_UPLOAD_TEST_GROUP") != nullptr;
    const bool cancel = std::getenv("QQ_UPLOAD_TEST_CANCEL") != nullptr;
    std::uint64_t previous = 0;
    std::size_t callbacks = 0;
    try {
        uploadFileData(file, [&](std::uint64_t bytes) {
            require(bytes > previous && bytes <= file.size, "non-monotonic upload progress");
            previous = bytes;
            ++callbacks;
        }, [&] { return cancel && callbacks >= 2; });
    } catch (const std::runtime_error &e) {
        if (cancel && std::string_view(e.what()) == "已取消发送" && previous < file.size) return;
        throw;
    }
    const auto chunk = file.group ? 1024 * 1024 : 32 * 1024;
    require(!cancel && previous == file.size && callbacks == (file.size + chunk - 1) / chunk,
            "incorrect final upload progress");
}

void testFileUploadAcknowledgements()
{
    const auto expectError = [](const auto &action, std::string_view expected) {
        try {
            action();
        } catch (const std::exception &error) {
            require(std::string_view(error.what()).find(expected)
                        != std::string_view::npos,
                    "file upload failed without retaining the error reason");
            return;
        }
        throw std::runtime_error("file upload accepted an invalid acknowledgement");
    };
    const auto chunkResponse = [](unsigned segmentCode, unsigned bodyLength = 0) {
        qq::BinaryWriter segment;
        writeProtoUInt(segment, 5, segmentCode);
        qq::BinaryWriter head;
        writeProtoMessage(head, 2, segment.data());
        writeProtoUInt(head, 3, 0);
        qq::BinaryWriter response;
        response.writeU8(0x28);
        response.writeU32(head.data().size());
        response.writeU32(bodyLength);
        response.writeBytes(head.data());
        response.writeU8(0x29);
        return response.take();
    };
    checkFileChunkResponse(chunkResponse(0));
    expectError([&] { checkFileChunkResponse(chunkResponse(103)); }, "103");
    expectError([&] { checkFileChunkResponse(chunkResponse(0, 16)); }, "长度");

    const auto feedResponse = [](bool includeEntry, unsigned entryCode) {
        qq::BinaryWriter entry;
        writeProtoUInt(entry, 1, entryCode);
        if (entryCode != 0) writeProtoString(entry, 2, "server detail");
        qq::BinaryWriter feed;
        writeProtoUInt(feed, 1, 0);
        if (includeEntry) writeProtoMessage(feed, 4, entry.data());
        qq::BinaryWriter body;
        writeProtoMessage(body, 5, feed.data());
        return buildOidbEnvelope(0x6d9, 4, body.data());
    };
    checkGroupFileFeedResponse(feedResponse(true, 0));
    expectError([&] { checkGroupFileFeedResponse(feedResponse(true, 123)); },
                "server detail");
    expectError([&] { checkGroupFileFeedResponse(feedResponse(false, 0)); },
                "未返回文件结果");
}
}

int main()
{
    try {
        if (std::getenv("QQ_UPLOAD_TEST_PORT")) {
            testLoopbackUpload();
            return 0;
        }
        testUploadSignature();
        testImageElements();
        testBatchMentions();
        testFileHashing();
        testFileUploadAcknowledgements();
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
