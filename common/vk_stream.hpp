#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

namespace vgpu {

class ByteWriter {
public:
    ByteWriter() = default;
    explicit ByteWriter(size_t reserve_bytes) { buf_.reserve(reserve_bytes); }

    template <typename T>
    void write_pod(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
        buf_.insert(buf_.end(), p, p + sizeof(T));
    }

    void write_u8(uint8_t v)   { write_pod(v); }
    void write_u32(uint32_t v) { write_pod(v); }
    void write_i32(int32_t v)  { write_pod(v); }
    void write_u64(uint64_t v) { write_pod(v); }
    void write_f32(float v)    { write_pod(v); }

    void write_bytes(const void* data, size_t len) {
        if (len == 0) return;
        const uint8_t* p = static_cast<const uint8_t*>(data);
        buf_.insert(buf_.end(), p, p + len);
    }

    void write_string(const char* s) {
        if (!s) {
            write_u32(0);
            return;
        }
        uint32_t len = static_cast<uint32_t>(std::strlen(s));
        write_u32(len);
        write_bytes(s, len);
    }

    template <typename T>
    void write_array(const T* arr, uint32_t count) {
        static_assert(std::is_trivially_copyable_v<T>);
        write_u32(count);
        if (count > 0 && arr) {
            write_bytes(arr, static_cast<size_t>(count) * sizeof(T));
        }
    }

    const std::vector<uint8_t>& data() const { return buf_; }
    std::vector<uint8_t>& mutable_data() { return buf_; }
    size_t size() const { return buf_.size(); }
    void clear() { buf_.clear(); }

private:
    std::vector<uint8_t> buf_;
};

class ByteReader {
public:
    ByteReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

    bool ok() const { return ok_; }
    size_t remaining() const { return ok_ && pos_ <= size_ ? (size_ - pos_) : 0; }

    template <typename T>
    bool read_pod(T& out) {
        static_assert(std::is_trivially_copyable_v<T>);
        if (!ok_ || pos_ + sizeof(T) > size_) {
            ok_ = false;
            return false;
        }
        std::memcpy(&out, data_ + pos_, sizeof(T));
        pos_ += sizeof(T);
        return true;
    }

    uint8_t  read_u8()  { uint8_t  v = 0; read_pod(v); return v; }
    uint32_t read_u32() { uint32_t v = 0; read_pod(v); return v; }
    int32_t  read_i32() { int32_t  v = 0; read_pod(v); return v; }
    uint64_t read_u64() { uint64_t v = 0; read_pod(v); return v; }
    float    read_f32() { float    v = 0; read_pod(v); return v; }

    bool read_bytes(void* dst, size_t len) {
        if (!ok_ || pos_ + len > size_) {
            ok_ = false;
            return false;
        }
        if (len > 0) std::memcpy(dst, data_ + pos_, len);
        pos_ += len;
        return true;
    }

    std::string read_string() {
        uint32_t len = read_u32();
        if (!ok_ || len > remaining()) {
            ok_ = false;
            return {};
        }
        std::string s(reinterpret_cast<const char*>(data_ + pos_), len);
        pos_ += len;
        return s;
    }

    template <typename T>
    std::vector<T> read_array() {
        static_assert(std::is_trivially_copyable_v<T>);
        uint32_t count = read_u32();
        if (!ok_ || static_cast<size_t>(count) * sizeof(T) > remaining()) {
            ok_ = false;
            return {};
        }
        std::vector<T> out(count);
        if (count > 0) {
            std::memcpy(out.data(), data_ + pos_, static_cast<size_t>(count) * sizeof(T));
            pos_ += static_cast<size_t>(count) * sizeof(T);
        }
        return out;
    }

    const uint8_t* ptr() const { return data_ + pos_; }
    void skip(size_t n) {
        if (!ok_ || pos_ + n > size_) {
            ok_ = false;
            return;
        }
        pos_ += n;
    }

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    size_t pos_ = 0;
    bool ok_ = true;
};

} // namespace vgpu
