// SPDX-License-Identifier: Apache-2.0
//
// Fuzz target: what qmpctl does with bytes it did not produce.
//   mode 0  parse_reflection() on arbitrary text (a service's reflection JSON is untrusted)
//   mode 1  decode() of an arbitrary payload of a Kitchen message; when it is accepted,
//           the JSON must encode again and decode to the same JSON (round trip)
//   mode 2  encode() of arbitrary JSON; what it accepts must decode
//   mode 3  base64_decode() of arbitrary text; what it accepts must re-encode to bytes that
//           decode to the same bytes
// The first input byte picks the mode, the second the message.
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "codec.hpp"
#include "kitchen.qmp.h"
#include "reflect.hpp"

namespace {

using qmpctl::Json;

const qmpctl::Doc &kitchen() {
    static const qmpctl::Doc doc = [] {
        qmpctl::Doc d;
        std::string err;
        const std::string text(
            reinterpret_cast<const char *>(qmp_test_kitchen_v1_Kitchen_reflect_json),
            qmp_test_kitchen_v1_Kitchen_reflect_json_len);
        if (!qmpctl::parse_reflection(text, d, err)) {
            std::abort();
        }
        return d;
    }();
    return doc;
}

const std::vector<std::string> &message_names() {
    static const std::vector<std::string> names = [] {
        std::vector<std::string> n;
        for (const auto &kv : kitchen().messages) {
            n.push_back(kv.first);
        }
        return n;
    }();
    return names;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2) {
        return 0;
    }
    const unsigned mode = data[0] % 4U;
    const std::string &name = message_names()[data[1] % message_names().size()];
    data += 2;
    size -= 2;
    std::string err;
    if (mode == 0) {
        qmpctl::Doc doc;
        (void)qmpctl::parse_reflection(std::string(reinterpret_cast<const char *>(data), size), doc,
                                       err);
        return 0;
    }
    const qmpctl::Doc &doc = kitchen();
    const qmpctl::Message *msg = doc.find_message(name);
    if (msg == nullptr) {
        std::abort();
    }
    if (mode == 1) {
        // decode() wants exactly the message size: pad or cut the input to it.
        std::vector<uint8_t> payload(data, data + size);
        payload.resize(msg->size, 0);
        Json j;
        if (!qmpctl::decode(doc, name, payload.data(), payload.size(), j, err)) {
            return 0;
        }
        qmpctl::Payload again;
        if (!qmpctl::encode(doc, name, j, again, err)) {
            std::abort(); // what decode printed, encode must take back
        }
        Json j2;
        if (!qmpctl::decode(doc, name, again.data(), again.size(), j2, err) || j2 != j) {
            std::abort();
        }
        return 0;
    }
    if (mode == 2) {
        const Json j = Json::parse(data, data + size, nullptr, false);
        if (j.is_discarded()) {
            return 0;
        }
        qmpctl::Payload payload;
        if (!qmpctl::encode(doc, name, j, payload, err)) {
            return 0;
        }
        Json back;
        if (!qmpctl::decode(doc, name, payload.data(), payload.size(), back, err)) {
            std::abort(); // an encoded payload is always in range
        }
        return 0;
    }
    std::vector<uint8_t> bytes;
    if (qmpctl::base64_decode(std::string(reinterpret_cast<const char *>(data), size), bytes)) {
        std::vector<uint8_t> again;
        if (!qmpctl::base64_decode(qmpctl::base64_encode(bytes.data(), bytes.size()), again) ||
            again != bytes) {
            std::abort();
        }
    }
    return 0;
}
