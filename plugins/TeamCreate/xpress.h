// Chunk compression through Windows' XPRESS Huffman codec (cabinet.dll). One Codec per thread.
#pragma once
#include <windows.h>
#include <compressapi.h>
#include <string>
#pragma comment(lib, "cabinet.lib")

namespace xpress
{
    struct Codec
    {
        COMPRESSOR_HANDLE c = nullptr; DECOMPRESSOR_HANDLE d = nullptr;
        ~Codec() { if (c) CloseCompressor(c); if (d) CloseDecompressor(d); }
        // False when the input does not shrink
        bool Compress(const std::string& in, std::string& out)
        {
            if (in.empty() || (!c && !CreateCompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &c))) return false;
            out.assign(in.size(), '\0'); SIZE_T n = 0;
            if (!::Compress(c, in.data(), in.size(), &out[0], out.size(), &n) || n == 0 || n >= in.size()) { out.clear(); return false; }
            out.resize(n); return true;
        }
        bool Decompress(const std::string& in, size_t rawSize, std::string& out)
        {
            if (!rawSize || in.empty() || (!d && !CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &d))) return false;
            out.assign(rawSize, '\0'); SIZE_T n = 0;
            return ::Decompress(d, in.data(), in.size(), &out[0], rawSize, &n) && n == rawSize;
        }
        bool SelfTest() { std::string z, back, sample(64 * 1024, 'a'); for (size_t i = 0; i < sample.size(); i += 7) sample[i] = char('b' + i % 20); return Compress(sample, z) && Decompress(z, sample.size(), back) && back == sample; }
    };
}
