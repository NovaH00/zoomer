#include <print>
#include <string>

#include <parseq.hpp>
#include <image/image.hpp>


void test_parseq() {

}

int main() {
    parseq::RuntimeConfig config;
    config.encoder_threads = 12;
    config.decoder_threads = 12;
    auto model = parseq::PARSeq(
        parseq::PARSeqVariant::PATCH16_224,
        config
    );

    parseq::Image img("word.png");
    // Alternatively, Image can be constructed
    // from vector<unsigned char> or const unsigned char*
    // so it's easy to manipulate in memory without save
    // to the filesystem
    auto result = model.predict(img);
    std::println("{}", result.text);
    return 0;
}
