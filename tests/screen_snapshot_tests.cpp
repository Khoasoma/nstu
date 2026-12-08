#include "nstu/screen_snapshot.hpp"

#include "nstu/auth.hpp"
#include "nstu/control_channel.hpp"
#include "nstu/control_messages.hpp"
#include "nstu/protocol.hpp"

#include <windows.h>
#include <wincrypt.h>

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

static_assert(nstu::control::kMaximumSnapshotTransportJpegBytes == 65492);
static_assert(
    nstu::control::kMaximumSnapshotTransportJpegBytes +
        nstu::control::kSnapshotFrameHeaderBytes +
        nstu::control::kAuthenticatedCommandOverheadBytes ==
    nstu::protocol::kMaxCommandPayload);

namespace {

std::vector<std::byte> fixture_jpeg() {
    constexpr char encoded[] =
        "/9j/4AAQSkZJRgABAQEAYABgAAD/2wBDAAMCAgMCAgMDAwMEAwMEBQgFBQQE"
        "BQoHBwYIDAoMDAsKCwsNDhIQDQ4RDgsLEBYQERMUFRUVDA8XGBYUGBIUFRT/"
        "2wBDAQMEBAUEBQkFBQkUDQsNFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQU"
        "FBQUFBQUFBQUFBQUFBQUFBQUFBQUFBT/wAARCAACAAIDASIAAhEBAxEB/8QA"
        "HwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFB"
        "AQAAAF9AQIDAAQRBRIhMUEGE1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkKF"
        "hcYGRolJicoKSo0NTY3ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dn"
        "d4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLDxMXGx8"
        "jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEAAwEBAQEBAQE"
        "BAQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAECAxEE"
        "BSExBhJBUQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYkNOEl8RcYGRomJygpK"
        "jU2Nzg5OkNERUZHSElKU1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOEhYaHiI"
        "mKkpOUlZaXmJmaoqOkpaanqKmqsrO0tba3uLm6wsPExcbHyMnK0tPU1dbX2Nn"
        "a4uPk5ebn6Onq8vP09fb3+Pn6/9oADAMBAAIRAxEAPwD7V/Z2+C3w91v9n74Z"
        "ajqPgTwzf6heeF9MuLm7utHt5JZ5XtImd3dkJZmJJJJySSTRRRXyOL/3ip/if"
        "5nwmO/3qr/il+bP/9k=";

    DWORD size = 0;
    const DWORD encoded_size = static_cast<DWORD>(sizeof(encoded) - 1);
    assert(CryptStringToBinaryA(encoded, encoded_size, CRYPT_STRING_BASE64,
                                nullptr, &size, nullptr, nullptr));
    std::vector<std::byte> bytes(size);
    assert(CryptStringToBinaryA(
        encoded, encoded_size, CRYPT_STRING_BASE64,
        reinterpret_cast<BYTE*>(bytes.data()), &size, nullptr, nullptr));
    bytes.resize(size);
    return bytes;
}

} // namespace

int main() {
    const auto jpeg = fixture_jpeg();
    nstu::screen::BgraImage decoded;
    std::string error;
    assert(nstu::screen::decode_jpeg(
        std::span<const std::byte>(jpeg), 2, 2, decoded, &error));
    assert(decoded.width == 2);
    assert(decoded.height == 2);
    assert(decoded.stride == 8);
    assert(decoded.pixels.size() == 16);

    assert(!nstu::screen::decode_jpeg(
        std::span<const std::byte>(jpeg), 3, 2, decoded, &error));
    assert(decoded.pixels.empty());

    assert(!nstu::screen::decode_jpeg(
        std::span<const std::byte>(jpeg), 0, 0, decoded, &error));
    assert(decoded.pixels.empty());

    std::vector<std::byte> oversized(
        nstu::control::kMaximumSnapshotJpegBytes + 1, std::byte{0});
    assert(!nstu::screen::decode_jpeg(
        std::span<const std::byte>(oversized), 2, 2, decoded, &error));
    assert(decoded.pixels.empty());

    constexpr std::byte not_jpeg[] = {
        std::byte{0x89}, std::byte{'P'}, std::byte{'N'}, std::byte{'G'}};
    assert(!nstu::screen::decode_jpeg(
        std::span<const std::byte>(not_jpeg), 2, 2, decoded, &error));
    assert(decoded.pixels.empty());

    nstu::screen::JpegImage capture;
    assert(!nstu::screen::capture_primary_screen_jpeg(
        capture,
        static_cast<std::uint16_t>(
            nstu::control::kMaximumSnapshotWidth + 1),
        nstu::control::kMaximumSnapshotHeight, 52,
        nstu::control::kMaximumSnapshotJpegBytes, &error));

    assert(!nstu::screen::capture_primary_screen_jpeg(
        capture, 480, 270, 52, 4095, &error));

    if (nstu::screen::capture_primary_screen_jpeg(
            capture, nstu::control::kMaximumSnapshotWidth,
            nstu::control::kMaximumSnapshotHeight, 72,
            nstu::control::kMaximumSnapshotTransportJpegBytes, &error)) {
        assert(!capture.bytes.empty());
        assert(capture.bytes.size() <=
               nstu::control::kMaximumSnapshotTransportJpegBytes);
        nstu::screen::BgraImage live_decoded;
        assert(nstu::screen::decode_jpeg(capture, live_decoded, &error));
    }

    // Exact maximum snapshot payload that fits inside an authenticated control
    // command frame (65,492 B JPEG + 20 B snapshot header + 24 B auth = 65,536 B).
    nstu::control::SnapshotFrame exact_max;
    exact_max.width = nstu::control::kMaximumSnapshotWidth;
    exact_max.height = nstu::control::kMaximumSnapshotHeight;
    exact_max.captured_at_unix_milliseconds = 12345;
    exact_max.jpeg.assign(
        nstu::control::kMaximumSnapshotTransportJpegBytes, std::byte{0x5a});
    exact_max.jpeg[0] = std::byte{0xff};
    exact_max.jpeg[1] = std::byte{0xd8};
    const auto exact_wire = nstu::control::encode_snapshot_frame(exact_max);
    assert(exact_wire.size() ==
           nstu::control::kSnapshotFrameHeaderBytes +
               nstu::control::kMaximumSnapshotTransportJpegBytes);
    const auto exact_decoded =
        nstu::control::decode_snapshot_frame(exact_wire);
    assert(exact_decoded.has_value());
    assert(exact_decoded->jpeg == exact_max.jpeg);

    nstu::security::Sha256Digest session_key{};
    for (std::size_t i = 0; i < session_key.size(); ++i) {
        session_key[i] = static_cast<std::byte>(0x10 + i);
    }
    const auto aead_keys = nstu::control::derive_aead_session_keys(session_key);
    assert(aead_keys.has_value());
    nstu::protocol::CommandEnvelope envelope;
    envelope.type = nstu::protocol::CommandType::snapshot_frame;
    envelope.request_id = 77;
    envelope.payload_bytes = static_cast<std::uint32_t>(exact_wire.size());

    const auto aead_payload = nstu::control::encode_authenticated_command_aead(
        aead_keys->client_to_server_key, aead_keys->client_to_server_iv,
        envelope, 1, exact_wire);
    assert(aead_payload.size() ==
           sizeof(std::uint32_t) + nstu::protocol::kCommandHeaderBytes +
               nstu::protocol::kMaxCommandPayload);
    nstu::protocol::TcpFrameParser parser;
    std::vector<nstu::protocol::TcpFrame> parsed_frames;
    assert(parser.feed(aead_payload, parsed_frames));
    assert(parsed_frames.size() == 1);
    const auto auth_decoded = nstu::control::decode_authenticated_command_aead(
        aead_keys->client_to_server_key, aead_keys->client_to_server_iv,
        parsed_frames[0], &error);
    assert(auth_decoded.has_value());
    const auto roundtrip_frame =
        nstu::control::decode_snapshot_frame(auth_decoded->payload);
    assert(roundtrip_frame.has_value());
    assert(roundtrip_frame->jpeg == exact_max.jpeg);

    const auto mac_payload = nstu::control::encode_authenticated_command(
        session_key, envelope, 2, exact_wire);
    assert(mac_payload.size() ==
           sizeof(std::uint32_t) + nstu::protocol::kCommandHeaderBytes +
               nstu::protocol::kMaxCommandPayload);
    parsed_frames.clear();
    assert(parser.feed(mac_payload, parsed_frames));
    assert(parsed_frames.size() == 1);
    const auto mac_decoded = nstu::control::decode_authenticated_command(
        session_key, parsed_frames[0], &error);
    assert(mac_decoded.has_value());
    const auto mac_roundtrip_frame =
        nstu::control::decode_snapshot_frame(mac_decoded->payload);
    assert(mac_roundtrip_frame.has_value());
    assert(mac_roundtrip_frame->jpeg == exact_max.jpeg);

    // One byte over the transport JPEG budget must reject cleanly at both encode
    // and decode boundaries without exceeding kMaxCommandPayload.
    auto over_max = exact_max;
    over_max.jpeg.push_back(std::byte{0xd9});
    assert(nstu::control::encode_snapshot_frame(over_max).empty());

    auto forged_over_max = exact_wire;
    const std::uint32_t over_bytes = static_cast<std::uint32_t>(
        nstu::control::kMaximumSnapshotTransportJpegBytes + 1);
    forged_over_max[16] = static_cast<std::byte>(over_bytes & 0xffu);
    forged_over_max[17] = static_cast<std::byte>((over_bytes >> 8u) & 0xffu);
    forged_over_max[18] = static_cast<std::byte>((over_bytes >> 16u) & 0xffu);
    forged_over_max[19] = static_cast<std::byte>((over_bytes >> 24u) & 0xffu);
    forged_over_max.push_back(std::byte{0xd9});
    assert(!nstu::control::decode_snapshot_frame(forged_over_max).has_value());
    return 0;
}
