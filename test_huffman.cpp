#include <iostream>
#include <vector>
#include <cassert>
#include "huffman.h"

int main() {
    HuffmanCodec codec;
    
    std::string testStr = "Huffman coding is a lossless data compression algorithm.";
    std::vector<uint8_t> input(testStr.begin(), testStr.end());

    std::cout << "Original: " << testStr << " (" << input.size() << " bytes)" << std::endl;

    auto compressed = codec.compress(input);
    std::cout << "Compressed: " << compressed.size() << " bytes (including 1024B freq table)" << std::endl;

    std::vector<uint8_t> decompressed;
    bool ok = codec.decompress(compressed, decompressed, input.size());
    assert(ok);

    // Wrong expected size and truncated streams must be rejected
    std::vector<uint8_t> scratch;
    assert(!codec.decompress(compressed, scratch, input.size() + 1));
    std::vector<uint8_t> truncated(compressed.begin(), compressed.end() - 10);
    assert(!codec.decompress(truncated, scratch, input.size()));
    std::string result(decompressed.begin(), decompressed.end());

    std::cout << "Decompressed: " << result << std::endl;

    assert(testStr == result);
    std::cout << "Verification SUCCESSFUL!" << std::endl;

    return 0;
}
