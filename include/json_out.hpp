// json_out.hpp - tiny JSON writer (no dependencies). Enough for flat/nested result files.
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

class JsonWriter {
public:
    JsonWriter() { s_ += '{'; first_.push_back(true); }
    void begin_object(const char* key) { sep(); key_(key); s_ += '{'; first_.push_back(true); }
    void end_object() { s_ += '}'; first_.pop_back(); }
    void kv(const char* key, double v)         { sep(); key_(key); char b[64]; std::snprintf(b, sizeof b, "%.6g", v); s_ += b; }
    void kv(const char* key, std::uint64_t v)  { sep(); key_(key); s_ += std::to_string(v); }
    void kv(const char* key, std::int64_t v)   { sep(); key_(key); s_ += std::to_string(v); }
    void kv(const char* key, int v)            { kv(key, std::int64_t(v)); }
    void kv(const char* key, unsigned v)       { kv(key, std::uint64_t(v)); }
    void kv(const char* key, bool v)           { sep(); key_(key); s_ += v ? "true" : "false"; }
    void kv(const char* key, const std::string& v) { sep(); key_(key); s_ += '"'; for (char c : v) { if (c == '"' || c == '\\') s_ += '\\'; s_ += c; } s_ += '"'; }
    void kv(const char* key, const char* v)    { kv(key, std::string(v)); }
    std::string finish() { s_ += "}\n"; return s_; }
    bool write_file(const std::string& path) { std::string out = finish(); FILE* f = std::fopen(path.c_str(), "w"); if (!f) return false; std::fwrite(out.data(), 1, out.size(), f); std::fclose(f); return true; }
private:
    void sep() { if (!first_.back()) s_ += ','; first_.back() = false; }
    void key_(const char* k) { s_ += '"'; s_ += k; s_ += "\":"; }
    std::string s_; std::vector<bool> first_;
};
