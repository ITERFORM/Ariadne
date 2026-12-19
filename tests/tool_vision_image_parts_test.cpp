// tests/tool_vision_image_parts_test.cpp — ground truth for the native-vision path:
// view_image's payload rides the message as an image part, and an unterminated
// marker is never swallowed out of the tool's text.
#include "dd/tools/vision_tool.hpp"
#include "dd/core/message.hpp"
#include "dd/core/json.hpp"
#include "dd/core/sha256.hpp"
#include "dd/tools/registry.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

static int failures = 0;
#define CHECK(cond, label) do { if (!(cond)) { \
    std::fprintf(stderr, "FAIL %s\n", label); ++failures; } } while (0)

using namespace dd;

static std::string slurp(const std::string& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return "";
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

int main(int argc, char** argv) {
    // A real image file may be passed (the runner passes one when it has one);
    // otherwise a PNG-headed body is written under DD_TEST_TMP. sniff_mime only
    // reads the container's head — the repo never decodes the pixels — so the
    // synthetic file exercises the same contract as a real one.
    std::string img = (argc > 1) ? argv[1] : "";
    std::string synth;
    const char* tmp = std::getenv("DD_TEST_TMP");
    if (img.empty() && tmp) {
        synth = std::string(tmp) + "/vision_sample.png";
        std::ofstream o(synth, std::ios::binary);
        const char magic[8] = {'\x89','P','N','G','\r','\n','\x1a','\n'};
        o.write(magic, 8);
        for (int i = 0; i < 64; ++i) o.put(static_cast<char>(i));
        o.close();
        img = synth;
    }

    // ---- the handler's own contract -------------------------------------
    const auto handler = tools::make_vision_tool();
    {
        core::Json a = core::json_obj();
        core::obj_set(a, "path", core::json_str(img));
        const std::string raw = slurp(img);
        const std::string res = handler(a);
        CHECK(!img.empty(), "sample file exists");
        CHECK(!raw.empty(), "sample is readable");
        CHECK(res.find("is on the wire as an image") != std::string::npos, "handler: fact sentence present");
        CHECK(res.find("sha256=") != std::string::npos, "handler: digest named in the text");
        CHECK(res.find("mime=image/png") != std::string::npos, "handler: sniffed mime is image/png");
        CHECK(res.find(core::sha256_hex(raw)) != std::string::npos, "handler: text digest equals sha256 of the bytes");

        // ---- the lift: the marker becomes an ImageRef, the text keeps the fact ----
        core::Message m;
        m.role = "tool";
        m.tool_call_id = "call_1";
        m.content = res;
        core::extract_tool_images(m);
        CHECK(m.images.size() == 1, "lift: exactly one image rides the message");
        if (m.images.size() == 1) {
            CHECK(m.images[0].mime == "image/png", "lift: mime survives");
            CHECK(m.images[0].digest == core::sha256_hex(raw), "lift: digest survives");
            CHECK(!m.images[0].b64.empty(), "lift: the payload survives");
        }
        CHECK(m.content.find("is on the wire as an image") != std::string::npos, "lift: the fact text is not eaten");
        CHECK(m.content.size() < res.size(), "lift: the marker was cut out of the text");

        // ---- the wire: message_to_json ships the OpenAI multimodal shape ----
        const std::string wire = core::json_dump(core::message_to_json(m));
        CHECK(wire.find("\"image_url\"") != std::string::npos, "wire: an image_url part is emitted");
        CHECK(wire.find("data:image/png;base64,") != std::string::npos, "wire: the payload is a png data URI");
        CHECK(wire.find("is on the wire as an image") != std::string::npos, "wire: the text part ships beside the image");
        CHECK(wire.find("\"role\":\"tool\"") != std::string::npos, "wire: role survives");

        // ---- the round trip: the same JSON comes home as the same message ----
        const core::Json parsed = core::json_parse(wire);
        const core::Message back = core::message_from_json(parsed);
        CHECK(back.images.size() == 1, "round trip: the image comes back");
        const bool same_payload = (back.images.size() == 1 && m.images.size() == 1 &&
                                   back.images[0].b64 == m.images[0].b64);
        const bool same_mime = (back.images.size() == 1 && m.images.size() == 1 &&
                                back.images[0].mime == m.images[0].mime);
        const bool digest_not_recomputed = (back.images.size() == 1 && back.images[0].digest.empty());
        CHECK(same_mime, "round trip: same mime");
        CHECK(digest_not_recomputed, "round trip: the digest is not recomputed on the way home");
        CHECK(back.content.find("sha256=") != std::string::npos, "round trip: the text still names the digest");
        CHECK(same_payload, "round trip: same payload");
        CHECK(back.content.find("is on the wire") != std::string::npos, "round trip: the text part returns to the text");
    }

    // ---- an unterminated marker is left alone: malformed tool text must
    // never swallow content on either side of it (the invariant the comment
    // in message.cpp:166 states). Feed the fact sentence plus a lone marker
    // byte; nothing may be cut, and no image may appear.
    if (!img.empty()) {
        core::Json a = core::json_obj();
        core::obj_set(a, "path", core::json_str(img));
        const std::string res = handler(a);
        std::string head_only = res;
        std::size_t ctrl = head_only.size();
        for (std::size_t i = 0; i < head_only.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(head_only[i]);
            if (c < 0x20) { ctrl = i; break; }
        }
        if (ctrl < res.size()) {
            core::Message m;
            m.role = "tool";
            m.content = std::string(res, 0, ctrl) + res[ctrl];   // marker opened, never closed
            core::extract_tool_images(m);
            CHECK(m.images.empty(), "unterminated marker: no image is invented");
            CHECK(m.content.size() >= std::string(res, 0, ctrl).size(), "unterminated marker: the text is not eaten");
        }
    }

    // ---- the doc-comment trap: source files quote the marker format with
    // placeholders, and a grep of them used to invent an image whose payload
    // was the literal text "<base64>" — 8 bytes, first byte 0x3c, which a
    // vision-capable server rejected with a 400 that stuck in the wire. A
    // marker that cannot be an image is text: never lifted, never eaten.
    {
        core::Message m;
        m.role = "tool";
        m.content = "src/x.hpp:6://   [[IMAGE <sha256-hex> <mime> <base64>]]\n"
                    "src/y.hpp:69:// Lift the [[IMAGE <sha256> <mime> <base64>]] payloads\n";
        core::extract_tool_images(m);
        CHECK(m.images.empty(), "doc placeholders: no image is invented");
        CHECK(m.content.find("[[IMAGE <sha256-hex> <mime> <base64>]]") != std::string::npos,
              "doc placeholders: the text is not eaten");
        CHECK(m.content.find("[[IMAGE <sha256> <mime> <base64>]]") != std::string::npos,
              "doc placeholders: the second comment is not eaten either");

        // A real marker beside the placeholders still lifts, and only its own
        // span is cut: the wire keeps one image, the docs stay readable.
        core::Message m2;
        m2.role = "tool";
        m2.content = "// [[IMAGE <sha256> <mime> <base64>]]\n"
                     "real: [[IMAGE deadbeefcafe image/png " + std::string(64, 'A') + "]]\n";
        core::extract_tool_images(m2);
        CHECK(m2.images.size() == 1, "mixed: only the plausible marker lifts");
        if (m2.images.size() == 1) {
            CHECK(m2.images[0].mime == "image/png", "mixed: the real mime survives");
            CHECK(m2.images[0].b64 == std::string(64, 'A'), "mixed: the real payload survives");
        }
        CHECK(m2.content.find("// [[IMAGE <sha256> <mime> <base64>]]") != std::string::npos,
              "mixed: the placeholder stays text");
        CHECK(m2.content.find("deadbeefcafe") == std::string::npos, "mixed: the real marker is cut out");
        CHECK(m2.content.find("real:") != std::string::npos, "mixed: the text around the real marker stays");

        // The wire guard: an image lifted by an older build (placeholder in
        // .images, text already eaten) must not ship as an image part.
        core::Message m3;
        m3.role = "tool";
        m3.content = "fact sentence";
        core::ImageRef junk;
        junk.digest = "<sha256-hex>";
        junk.mime = "<mime>";
        junk.b64 = "<base64>";
        m3.images.push_back(junk);
        const std::string wire3 = core::json_dump(core::message_to_json(m3));
        CHECK(wire3.find("image_url") == std::string::npos, "wire guard: the junk image does not ship");
        CHECK(wire3.find("fact sentence") != std::string::npos, "wire guard: the text ships as plain content");
    }

    // ---- the refusals: a file that is not there, not an image, or too big ----
    {
        core::Json a = core::json_obj();
        core::obj_set(a, "path", core::json_str("/definitely/not/here.png"));
        CHECK(handler(a).find("cannot open") != std::string::npos, "refusal: missing file says cannot open");
        core::obj_set(a, "path", core::json_str(std::string()));
        CHECK(handler(a).find("requires 'path'") != std::string::npos, "refusal: empty path is refused");
        if (tmp) {
            const std::string notimg = std::string(tmp) + "/vision_notimage.bin";
            { std::ofstream o(notimg, std::ios::binary); o << "not an image in any container"; }
            core::Json b = core::json_obj();
            core::obj_set(b, "path", core::json_str(notimg));
            CHECK(handler(b).find("not a recognized image") != std::string::npos, "refusal: wrong magic is refused");
            const std::string big = std::string(tmp) + "/vision_toobig.bin";
            { std::ofstream o(big, std::ios::binary);
              o << "\x89PNG\r\n\x1a\n";
              for (long long i = 0; i < 9LL * 1024 * 1024; ++i) o.put('\0'); }
            core::Json c = core::json_obj();
            core::obj_set(c, "path", core::json_str(big));
            CHECK(handler(c).find("caps one image at") != std::string::npos, "refusal: the 8 MiB cap fires");
        }
    }

    // ---- the registration seam: the schema and the handler go in as one ToolEntry ----
    {
        tools::ToolRegistry reg;
        tools::ToolEntry e;
        e.name = "view_image";
        e.schema = tools::vision_tool_schema();
        e.handler = tools::make_vision_tool();
        reg.register_tool(e);
        const std::vector<std::string> names = reg.get_all_tool_names();
        bool found = false;
        for (const auto& n : names) found |= (n == "view_image");
        CHECK(found, "registration: view_image is in the registry the loop reads");
        const std::string s = core::json_dump(tools::vision_tool_schema());
        CHECK(s.find("\"path\"") != std::string::npos, "schema: takes a path");
        CHECK(s.find("\"parameters\"") != std::string::npos, "schema: the wrapper shape, not the bare parameters object");
        CHECK(s.find("required") != std::string::npos, "schema: path is required");
    }

    // ---- drop_image_parts: the wire adaptation for a server whose /props says it cannot decode ----
    {
        // A real, plausible image part: a mime with a slash and a base64 payload of the right alphabet.
        const auto real_image = [] {
            core::ImageRef ir;
            ir.digest = "0123456789abcdef";
            ir.mime = "image/png";
            ir.b64 = std::string(64, 'A') + "==";
            return ir;
        };
        {   // a message that loses a real image: parts cleared, text gains the omission marker, count returned
            core::Message m;
            m.role = "tool";
            m.content = "the picture is on the wire as an image, sha256=abc";
            m.images.push_back(real_image());
            std::vector<core::Message> msgs{m};
            const std::size_t n = core::drop_image_parts(msgs);
            CHECK(n == 1, "drop: one shippable part is counted");
            CHECK(msgs[0].images.empty(), "drop: the parts are off the wire copy");
            CHECK(msgs[0].content.find("1 image part(s) omitted") != std::string::npos &&
                      msgs[0].content.find("no vision") != std::string::npos,
                  "drop: the omission marker names the count and the reason");
            CHECK(msgs[0].content.find("sha256=abc") != std::string::npos, "drop: the text side survives — the digest still names the file");
        }
        {   // two real parts: the marker counts both
            std::vector<core::Message> msgs{[] {
                core::Message m;
                m.role = "tool";
                m.content = "two pictures";
                core::ImageRef a, b;
                a.mime = "image/png"; a.b64 = std::string(32, 'A');
                b.mime = "image/jpeg"; b.b64 = std::string(32, 'B');
                m.images.push_back(a);
                m.images.push_back(b);
                return m;
            }()};
            const std::size_t n = core::drop_image_parts(msgs);
            CHECK(n == 2 && msgs[0].content.find("2 image part(s) omitted") != std::string::npos,
                  "drop: every shippable part is counted");
        }
        {   // junk only (the doc-comment placeholders an older build lifted): nothing was on the wire, so no marker
            std::vector<core::Message> msgs{[] {
                core::Message m;
                m.role = "tool";
                m.content = "//   [[IMAGE <sha256-hex> <mime> <base64>]]";
                core::ImageRef junk;
                junk.mime = "<mime>";
                junk.b64 = "<base64>";
                m.images.push_back(junk);
                return m;
            }()};
            const std::size_t n = core::drop_image_parts(msgs);
            CHECK(n == 0, "drop: junk parts were never on the wire and are not counted");
            CHECK(msgs[0].content == "//   [[IMAGE <sha256-hex> <mime> <base64>]]", "drop: the text is untouched when nothing shippable went");
            CHECK(msgs[0].images.empty(), "drop: the junk is still cleared off the copy");
        }
        {   // mixed: one real, one junk — only the real one is counted and marked
            std::vector<core::Message> msgs{[] {
                core::Message m;
                m.role = "tool";
                m.content = "mixed";
                core::ImageRef real, junk;
                real.mime = "image/png"; real.b64 = std::string(64, 'C');
                junk.mime = "<mime>"; junk.b64 = "<base64>";
                m.images.push_back(real);
                m.images.push_back(junk);
                return m;
            }()};
            const std::size_t n = core::drop_image_parts(msgs);
            CHECK(n == 1 && msgs[0].content.find("1 image part(s) omitted") != std::string::npos,
                  "drop: the marker counts only what the wire would have carried");
        }
        {   // a message with no images at all is returned untouched
            std::vector<core::Message> msgs{[] {
                core::Message m;
                m.role = "user";
                m.content = "plain text";
                return m;
            }()};
            const std::size_t n = core::drop_image_parts(msgs);
            CHECK(n == 0 && msgs[0].content == "plain text" && msgs[0].images.empty(),
                  "drop: a text-only message passes through byte-identical");
        }
    }

    if (failures) std::fprintf(stderr, "%d vision-path checks failed\n", failures);
    else std::fprintf(stderr, "all vision-path tests passed\n");
    return failures ? 1 : 0;
}
