#pragma once
// Read-only memory mapping (POSIX mmap on PS5/Linux, MapViewOfFile on the Windows host build).

#include <cstddef>
#include <cstdint>
#include <string>

namespace gamesub {

class MappedFile {
public:
    MappedFile() = default;
    ~MappedFile();
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    bool open(const std::string& path, std::string& err);
    void close();

    const uint8_t* data() const noexcept { return data_; }
    size_t size() const noexcept { return size_; }
    bool is_open() const noexcept { return data_ != nullptr; }

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
#ifdef _WIN32
    void* file_ = nullptr;
    void* mapping_ = nullptr;
#else
    int fd_ = -1;
    bool heap_ = false; // read into memory (mmap refused)
#endif
};

bool file_exists(const std::string& path);
uint64_t file_size(const std::string& path);

} // namespace gamesub
