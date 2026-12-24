#include "rules/kpak.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <map>
#include <span>
#include <thread>

#include "core/hash.h"
#include "zstd.h"

namespace kiln::rules::kpak {

namespace {

void put_u32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i)
        p[i] = static_cast<uint8_t>(v >> (8 * i));
}
void put_u64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i)
        p[i] = static_cast<uint8_t>(v >> (8 * i));
}
uint32_t get_u32(const uint8_t* p) {
    uint32_t v = 0;
    for (int i = 3; i >= 0; --i)
        v = (v << 8) | p[i];
    return v;
}
uint64_t get_u64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i)
        v = (v << 8) | p[i];
    return v;
}

uint32_t blocks_of(uint64_t size) {
    return static_cast<uint32_t>((size + kBlockSize - 1) / kBlockSize);
}

// What the pack being replaced holds, by content: an asset there is reused
// only when its bytes, size, block size and level are the same.
struct Previous {
    std::ifstream file;
    struct Asset {
        uint64_t offset = 0, stored = 0;
        std::vector<uint32_t> blocks;
    };
    std::map<std::pair<std::array<uint8_t, 32>, uint64_t>, Asset> by_content;

    void open(const fs::path& path) {
        file.open(path, std::ios::binary);
        if (!file)
            return;
        std::array<uint8_t, kHeaderSize> head{};
        if (!file.read(reinterpret_cast<char*>(head.data()), head.size()) ||
            std::memcmp(head.data(), "KPAK3\0\0\0", 8) != 0 || get_u32(&head[16]) != kBlockSize ||
            get_u32(&head[20]) != static_cast<uint32_t>(kLevel))
            return;
        const uint32_t assets = get_u32(&head[8]), blocks = get_u32(&head[12]);
        const uint64_t table = get_u64(&head[24]), block_table = get_u64(&head[32]);
        std::vector<uint8_t> entries(size_t(assets) * kEntrySize), sizes(size_t(blocks) * 4);
        file.seekg(static_cast<std::streamoff>(table));
        if (!file.read(reinterpret_cast<char*>(entries.data()), static_cast<std::streamsize>(entries.size())))
            return;
        file.seekg(static_cast<std::streamoff>(block_table));
        if (!file.read(reinterpret_cast<char*>(sizes.data()), static_cast<std::streamsize>(sizes.size())))
            return;
        for (uint32_t i = 0; i < assets; ++i) {
            const uint8_t* e = &entries[size_t(i) * kEntrySize];
            Asset a;
            const uint64_t raw = get_u64(e + 48);
            a.offset = get_u64(e + 56);
            a.stored = get_u64(e + 64);
            const uint32_t first = get_u32(e + 76), count = blocks_of(raw);
            if (uint64_t(first) + count > blocks)
                return; // a damaged table: reuse nothing
            uint64_t sum = 0;
            for (uint32_t b = 0; b < count; ++b) {
                a.blocks.push_back(get_u32(&sizes[size_t(first + b) * 4]));
                sum += a.blocks.back();
            }
            if (sum != a.stored)
                return;
            std::array<uint8_t, 32> content;
            std::memcpy(content.data(), e + 16, 32);
            by_content.emplace(std::make_pair(content, raw), std::move(a));
        }
    }

    const Asset* find(const Input& in) const {
        auto it = by_content.find({in.content, in.size});
        return it == by_content.end() ? nullptr : &it->second;
    }
};

// One block to compress, and what it became.
struct Job {
    size_t input = 0;
    uint32_t block = 0;
    std::vector<uint8_t> out;
    std::string error;
};

void compress_jobs(std::vector<Job>& jobs, const std::vector<Input>& inputs) {
    std::atomic<size_t> next{0};
    auto work = [&] {
        ZSTD_CCtx* cctx = ZSTD_createCCtx();
        ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, kLevel);
        ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, 1);
        ZSTD_CCtx_setParameter(cctx, ZSTD_c_contentSizeFlag, 1);
        std::vector<uint8_t> raw;
        size_t open_input = SIZE_MAX;
        std::ifstream file;
        for (size_t i; (i = next.fetch_add(1)) < jobs.size();) {
            Job& job = jobs[i];
            const Input& in = inputs[job.input];
            const uint64_t begin = uint64_t(job.block) * kBlockSize;
            const size_t n = static_cast<size_t>(std::min<uint64_t>(kBlockSize, in.size - begin));
            if (open_input != job.input) {
                file = std::ifstream(in.file, std::ios::binary);
                open_input = job.input;
            }
            raw.resize(n);
            file.seekg(static_cast<std::streamoff>(begin));
            if (!file.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(n))) {
                job.error = in.name + " changed size while packing";
                file.clear();
                continue;
            }
            job.out.resize(ZSTD_compressBound(n));
            ZSTD_CCtx_reset(cctx, ZSTD_reset_session_only);
            const size_t got = ZSTD_compress2(cctx, job.out.data(), job.out.size(), raw.data(), n);
            if (ZSTD_isError(got))
                job.error = in.name + ": " + ZSTD_getErrorName(got);
            else
                job.out.resize(got);
        }
        ZSTD_freeCCtx(cctx);
    };
    const unsigned threads = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
    std::vector<std::thread> pool;
    for (unsigned t = 1; t < threads && t < jobs.size(); ++t)
        pool.emplace_back(work);
    work();
    for (auto& t : pool)
        t.join();
}

} // namespace

bool write(const fs::path& out_path, const std::vector<Input>& inputs, const fs::path& previous_path,
           Written& written, std::string& error) {
    Previous previous;
    previous.open(previous_path);

    uint64_t block_count = 0;
    for (const Input& in : inputs)
        block_count += blocks_of(in.size);
    if (inputs.size() > UINT32_MAX || block_count > UINT32_MAX) {
        error = "pack: too many assets or blocks";
        return false;
    }
    const uint64_t block_table = kHeaderSize + inputs.size() * kEntrySize;
    const uint64_t data_start = block_table + block_count * 4;

    std::ofstream file(out_path, std::ios::binary | std::ios::trunc);
    if (!file) {
        error = "pack: cannot write " + out_path.generic_string();
        return false;
    }
    {
        // The tables are written last, once the blocks' sizes are known.
        const std::vector<char> zero(static_cast<size_t>(data_start), 0);
        file.write(zero.data(), static_cast<std::streamsize>(zero.size()));
    }

    written.placed.assign(inputs.size(), {});
    std::vector<uint8_t> entries(inputs.size() * kEntrySize);
    std::vector<uint8_t> sizes(static_cast<size_t>(block_count) * 4);
    uint64_t offset = data_start;
    uint32_t first_block = 0;
    std::vector<char> copy(1 << 20);

    // Up to 64 MB of blocks compress at once, then go out in order.
    constexpr size_t kBatch = (64u << 20) / kBlockSize;
    std::vector<Job> jobs;
    auto flush = [&]() -> bool {
        compress_jobs(jobs, inputs);
        for (Job& job : jobs) {
            if (!job.error.empty()) {
                error = "pack: " + job.error;
                return false;
            }
            Placed& placed = written.placed[job.input];
            if (job.block == 0)
                placed.offset = offset;
            put_u32(&sizes[size_t(first_block) * 4], static_cast<uint32_t>(job.out.size()));
            first_block++;
            file.write(reinterpret_cast<const char*>(job.out.data()), static_cast<std::streamsize>(job.out.size()));
            offset += job.out.size();
            placed.stored += job.out.size();
            written.compressed++;
        }
        jobs.clear();
        return true;
    };

    for (size_t i = 0; i < inputs.size(); ++i) {
        const Input& in = inputs[i];
        const uint32_t count = blocks_of(in.size);
        if (const Previous::Asset* old = previous.find(in)) {
            if (!flush())
                return false;
            Placed& placed = written.placed[i];
            placed.offset = offset;
            placed.stored = old->stored;
            placed.reused = true;
            for (uint32_t b = 0; b < count; ++b)
                put_u32(&sizes[size_t(first_block++) * 4], old->blocks[b]);
            previous.file.clear();
            previous.file.seekg(static_cast<std::streamoff>(old->offset));
            for (uint64_t left = old->stored; left > 0;) {
                const size_t n = static_cast<size_t>(std::min<uint64_t>(left, copy.size()));
                if (!previous.file.read(copy.data(), static_cast<std::streamsize>(n))) {
                    error = "pack: the previous pack could not be read";
                    return false;
                }
                file.write(copy.data(), static_cast<std::streamsize>(n));
                left -= n;
            }
            offset += old->stored;
            continue;
        }
        if (count == 0)
            written.placed[i].offset = offset;
        for (uint32_t b = 0; b < count; ++b) {
            jobs.push_back({i, b, {}, {}});
            if (jobs.size() >= kBatch && !flush())
                return false;
        }
    }
    if (!flush())
        return false;

    first_block = 0;
    for (size_t i = 0; i < inputs.size(); ++i) {
        const Input& in = inputs[i];
        uint8_t* e = &entries[i * kEntrySize];
        std::memcpy(e, in.id.data(), 16);
        std::memcpy(e + 16, in.content.data(), 32);
        put_u64(e + 48, in.size);
        put_u64(e + 56, written.placed[i].offset);
        put_u64(e + 64, written.placed[i].stored);
        put_u32(e + 72, in.type);
        put_u32(e + 76, first_block);
        first_block += blocks_of(in.size);
    }
    const Hash256 hash = Hash256::of_bytes(std::span<const uint8_t>(entries.data(), entries.size()));
    written.build_hash = hash.bytes;
    written.blocks = block_count;

    std::array<uint8_t, kHeaderSize> head{};
    std::memcpy(head.data(), "KPAK3\0\0\0", 8);
    put_u32(&head[8], static_cast<uint32_t>(inputs.size()));
    put_u32(&head[12], static_cast<uint32_t>(block_count));
    put_u32(&head[16], kBlockSize);
    put_u32(&head[20], static_cast<uint32_t>(kLevel));
    put_u64(&head[24], kHeaderSize);
    put_u64(&head[32], block_table);
    put_u64(&head[40], data_start);
    std::memcpy(&head[48], hash.bytes.data(), 32);
    file.seekp(0);
    file.write(reinterpret_cast<const char*>(head.data()), head.size());
    file.write(reinterpret_cast<const char*>(entries.data()), static_cast<std::streamsize>(entries.size()));
    file.write(reinterpret_cast<const char*>(sizes.data()), static_cast<std::streamsize>(sizes.size()));
    if (!file.flush()) {
        error = "pack: cannot write " + out_path.generic_string();
        return false;
    }
    return true;
}

bool read_table(const fs::path& path, Table& table, std::string& error) {
    std::ifstream file(path, std::ios::binary);
    std::array<uint8_t, kHeaderSize> head{};
    if (!file.read(reinterpret_cast<char*>(head.data()), head.size()) || std::memcmp(head.data(), "KPAK3\0\0\0", 8) != 0) {
        error = "not a KPAK3 pack";
        return false;
    }
    const uint32_t assets = get_u32(&head[8]), blocks = get_u32(&head[12]);
    table.block_size = get_u32(&head[16]);
    table.level = get_u32(&head[20]);
    std::memcpy(table.build_hash.data(), &head[48], 32);
    std::vector<uint8_t> entries(size_t(assets) * kEntrySize), sizes(size_t(blocks) * 4);
    file.seekg(static_cast<std::streamoff>(get_u64(&head[24])));
    file.read(reinterpret_cast<char*>(entries.data()), static_cast<std::streamsize>(entries.size()));
    file.seekg(static_cast<std::streamoff>(get_u64(&head[32])));
    file.read(reinterpret_cast<char*>(sizes.data()), static_cast<std::streamsize>(sizes.size()));
    if (!file) {
        error = "the tables are cut short";
        return false;
    }
    table.entries.resize(assets);
    for (uint32_t i = 0; i < assets; ++i) {
        const uint8_t* e = &entries[size_t(i) * kEntrySize];
        Entry& out = table.entries[i];
        std::memcpy(out.id.data(), e, 16);
        std::memcpy(out.content.data(), e + 16, 32);
        out.raw = get_u64(e + 48);
        out.offset = get_u64(e + 56);
        out.stored = get_u64(e + 64);
        out.type = get_u32(e + 72);
        out.first_block = get_u32(e + 76);
    }
    table.blocks.resize(blocks);
    for (uint32_t b = 0; b < blocks; ++b)
        table.blocks[b] = get_u32(&sizes[size_t(b) * 4]);
    return true;
}

bool read_asset(const fs::path& path, const Table& table, size_t index, std::vector<uint8_t>& bytes,
                std::string& error) {
    const Entry& e = table.entries.at(index);
    std::ifstream file(path, std::ios::binary);
    std::vector<uint8_t> stored(static_cast<size_t>(e.stored));
    file.seekg(static_cast<std::streamoff>(e.offset));
    if (!file.read(reinterpret_cast<char*>(stored.data()), static_cast<std::streamsize>(stored.size()))) {
        error = "the blocks are cut short";
        return false;
    }
    bytes.resize(static_cast<size_t>(e.raw));
    size_t at = 0;
    const uint32_t count = blocks_of(e.raw);
    for (uint32_t b = 0; b < count; ++b) {
        const uint32_t size = table.blocks.at(e.first_block + b);
        const uint64_t begin = uint64_t(b) * table.block_size;
        const size_t want = static_cast<size_t>(std::min<uint64_t>(table.block_size, e.raw - begin));
        const size_t got = ZSTD_decompress(bytes.data() + begin, want, stored.data() + at, size);
        if (ZSTD_isError(got) || got != want) {
            error = "block " + std::to_string(b) + " is damaged" +
                    (ZSTD_isError(got) ? std::string(": ") + ZSTD_getErrorName(got) : std::string());
            return false;
        }
        at += size;
    }
    return true;
}

} // namespace kiln::rules::kpak
