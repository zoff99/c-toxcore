/* Small stand-alone driver for the LLVMFuzzerTestOneInput() harnesses.
 *
 * libFuzzer can not be linked into a Fil-C program, so this does the job
 * without coverage feedback: it takes seed inputs (files) or random data,
 * mutates them and feeds them to the harness until the time is up.
 *
 * The input of the current run is always in the file given with -cur, so
 * when Fil-C stops the program with a panic, that file holds the input that
 * triggered it.
 *
 * usage: driver -seed N -time SECONDS -maxlen BYTES -cur FILE [seed files...]
 *        driver -replay FILE
 */
#include <fcntl.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

namespace {

uint64_t rng_state = 88172645463325252ULL;

uint64_t rnd()
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

uint32_t rnd_below(uint32_t n) { return n == 0 ? 0 : static_cast<uint32_t>(rnd() % n); }

const uint8_t interesting8[] = {0x00, 0x01, 0x02, 0x10, 0x20, 0x40, 0x7f, 0x80, 0x81, 0xc0, 0xfe, 0xff};
const uint32_t interesting32[] = {0u, 1u, 0x7fu, 0x80u, 0xffu, 0x100u, 0x7fffu, 0x8000u, 0xffffu,
    0x10000u, 0x7fffffffu, 0x80000000u, 0xfffffffeu, 0xffffffffu};

std::vector<uint8_t> read_file(const char *name)
{
    std::vector<uint8_t> out;
    FILE *f = std::fopen(name, "rb");
    if (f == nullptr) {
        std::fprintf(stderr, "can not read %s\n", name);
        std::exit(2);
    }
    uint8_t buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        out.insert(out.end(), buf, buf + n);
    }
    std::fclose(f);
    return out;
}

void mutate(std::vector<uint8_t> &d, size_t maxlen)
{
    const uint32_t count = 1 + rnd_below(8);
    for (uint32_t m = 0; m < count; ++m) {
        const uint32_t kind = rnd_below(12);
        const size_t len = d.size();
        if (len == 0 && kind != 5 && kind != 6) {
            continue;
        }
        switch (kind) {
        case 0: // flip one bit
            d[rnd_below(len)] ^= static_cast<uint8_t>(1u << rnd_below(8));
            break;
        case 1: // random byte
            d[rnd_below(len)] = static_cast<uint8_t>(rnd());
            break;
        case 2: // interesting byte
            d[rnd_below(len)] = interesting8[rnd_below(sizeof(interesting8))];
            break;
        case 3: { // interesting 16 or 32 bit value, either byte order
            const uint32_t v = interesting32[rnd_below(sizeof(interesting32) / sizeof(interesting32[0]))];
            const size_t w = rnd_below(2) == 0 ? 2 : 4;
            if (len < w) {
                break;
            }
            const size_t pos = rnd_below(len - w + 1);
            const bool big = rnd_below(2) == 0;
            for (size_t i = 0; i < w; ++i) {
                const size_t shift = 8 * (big ? (w - 1 - i) : i);
                d[pos + i] = static_cast<uint8_t>(v >> shift);
            }
            break;
        }
        case 4: { // add or subtract a small number
            const size_t pos = rnd_below(len);
            d[pos] = static_cast<uint8_t>(d[pos] + static_cast<int>(rnd_below(33)) - 16);
            break;
        }
        case 5: { // insert random bytes
            const size_t n = 1 + rnd_below(rnd_below(4) == 0 ? 256 : 8);
            if (len + n > maxlen) {
                break;
            }
            const size_t pos = rnd_below(len + 1);
            std::vector<uint8_t> ins(n);
            for (auto &b : ins) {
                b = static_cast<uint8_t>(rnd());
            }
            d.insert(d.begin() + pos, ins.begin(), ins.end());
            break;
        }
        case 6: { // insert a run of one byte
            const size_t n = 1 + rnd_below(64);
            if (len + n > maxlen) {
                break;
            }
            const size_t pos = rnd_below(len + 1);
            d.insert(d.begin() + pos, n, interesting8[rnd_below(sizeof(interesting8))]);
            break;
        }
        case 7: { // delete a chunk
            const size_t n = 1 + rnd_below(rnd_below(4) == 0 ? 256 : 8);
            if (n >= len) {
                break;
            }
            const size_t pos = rnd_below(len - n + 1);
            d.erase(d.begin() + pos, d.begin() + pos + n);
            break;
        }
        case 8: { // copy a chunk over another place
            const size_t n = 1 + rnd_below(len < 64 ? len : 64);
            const size_t from = rnd_below(len - n + 1);
            const size_t to = rnd_below(len - n + 1);
            std::memmove(d.data() + to, d.data() + from, n);
            break;
        }
        case 9: { // duplicate a chunk (insert the copy)
            const size_t n = 1 + rnd_below(len < 128 ? len : 128);
            if (len + n > maxlen) {
                break;
            }
            const size_t from = rnd_below(len - n + 1);
            std::vector<uint8_t> chunk(d.begin() + from, d.begin() + from + n);
            const size_t pos = rnd_below(len + 1);
            d.insert(d.begin() + pos, chunk.begin(), chunk.end());
            break;
        }
        case 10: // cut the end off
            d.resize(rnd_below(len + 1));
            break;
        case 11: { // overwrite a chunk with random bytes
            const size_t n = 1 + rnd_below(len < 32 ? len : 32);
            const size_t pos = rnd_below(len - n + 1);
            for (size_t i = 0; i < n; ++i) {
                d[pos + i] = static_cast<uint8_t>(rnd());
            }
            break;
        }
        }
    }
    if (d.size() > maxlen) {
        d.resize(maxlen);
    }
}

}

int main(int argc, char **argv)
{
    uint64_t seed = 1;
    long seconds = 10;
    size_t maxlen = 4096;
    const char *cur = "cur.bin";
    std::vector<std::vector<uint8_t>> seeds;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-replay") == 0 && i + 1 < argc) {
            const std::vector<uint8_t> d = read_file(argv[i + 1]);
            LLVMFuzzerTestOneInput(d.data(), d.size());
            std::printf("replay of %zu bytes done, no panic\n", d.size());
            return 0;
        } else if (std::strcmp(argv[i], "-seed") == 0 && i + 1 < argc) {
            seed = std::strtoull(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "-time") == 0 && i + 1 < argc) {
            seconds = std::strtol(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "-maxlen") == 0 && i + 1 < argc) {
            maxlen = std::strtoull(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "-cur") == 0 && i + 1 < argc) {
            cur = argv[++i];
        } else {
            seeds.push_back(read_file(argv[i]));
        }
    }

    rng_state ^= seed * 0x9e3779b97f4a7c15ULL;
    for (int i = 0; i < 16; ++i) {
        rnd();
    }

    const int fd = open(cur, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        std::perror("open -cur file");
        return 2;
    }

    const time_t end = std::time(nullptr) + seconds;
    uint64_t runs = 0;
    uint64_t bytes = 0;
    std::vector<uint8_t> d;

    while (std::time(nullptr) < end) {
        const uint32_t pick = rnd_below(10);
        if (!seeds.empty() && pick < 8) {
            // most of the time: a mutated seed
            d = seeds[rnd_below(seeds.size())];
            mutate(d, maxlen);
        } else if (!seeds.empty() && pick == 8) {
            // a seed as it is, or two seeds glued together
            d = seeds[rnd_below(seeds.size())];
            if (rnd_below(2) == 0) {
                const std::vector<uint8_t> &o = seeds[rnd_below(seeds.size())];
                d.insert(d.end(), o.begin(), o.end());
                if (d.size() > maxlen) {
                    d.resize(maxlen);
                }
            }
        } else {
            // random data: short most of the time, sometimes up to maxlen
            const size_t n = rnd_below(4) == 0 ? rnd_below(maxlen + 1) : rnd_below(maxlen < 256 ? maxlen + 1 : 257);
            d.resize(n);
            for (auto &b : d) {
                b = static_cast<uint8_t>(rnd());
            }
            if (rnd_below(2) == 0) {
                mutate(d, maxlen);
            }
        }

        // keep the input, in case this run ends in a panic
        if (ftruncate(fd, 0) != 0 || pwrite(fd, d.data(), d.size(), 0) != static_cast<ssize_t>(d.size())) {
            std::perror("write -cur file");
            return 2;
        }

        LLVMFuzzerTestOneInput(d.data(), d.size());
        ++runs;
        bytes += d.size();
    }

    close(fd);
    unlink(cur);
    std::printf("done: %llu runs, %llu bytes, no panic\n", static_cast<unsigned long long>(runs),
        static_cast<unsigned long long>(bytes));
    return 0;
}
