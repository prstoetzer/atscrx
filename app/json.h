// SPDX-License-Identifier: GPL-3.0-or-later
// Small JSON value with parser and serializer (settings, channels, guide).
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace tv {

class Json {
public:
    enum Type { Null, Bool, Number, String, Array, Object };
    Json() = default;
    Json(bool v) : t_(Bool), b_(v) {}
    Json(int v) : t_(Number), n_(v) {}
    Json(int64_t v) : t_(Number), n_((double)v) {}
    Json(uint64_t v) : t_(Number), n_((double)v) {}
    Json(double v) : t_(Number), n_(v) {}
    Json(const char* v) : t_(String), s_(v) {}
    Json(const std::string& v) : t_(String), s_(v) {}
    static Json array() {
        Json j;
        j.t_ = Array;
        return j;
    }
    static Json object() {
        Json j;
        j.t_ = Object;
        return j;
    }
    Type type() const { return t_; }
    bool is_null() const { return t_ == Null; }
    bool is_object() const { return t_ == Object; }
    bool is_array() const { return t_ == Array; }
    bool has(const std::string& k) const { return t_ == Object && o_.count(k); }

    const Json& operator[](const std::string& k) const;
    Json& operator[](const std::string& k);
    const Json& operator[](size_t i) const;
    void push(const Json& v) {
        if (t_ != Array) {
            *this = array();
        }
        a_.push_back(v);
    }
    size_t size() const { return t_ == Array ? a_.size() : t_ == Object ? o_.size() : 0; }
    const std::vector<Json>& items() const { return a_; }
    const std::map<std::string, Json>& members() const { return o_; }

    double num(double def = 0) const { return t_ == Number ? n_ : def; }
    int64_t i64(int64_t def = 0) const { return t_ == Number ? (int64_t)n_ : def; }
    int i(int def = 0) const { return t_ == Number ? (int)n_ : def; }
    bool b(bool def = false) const { return t_ == Bool ? b_ : def; }
    std::string str(const std::string& def = "") const { return t_ == String ? s_ : def; }

    std::string dump(int indent = 2) const;
    static bool parse(const std::string& text, Json& out, std::string* err = nullptr);

private:
    void dump_to(std::string& o, int indent, int level) const;
    Type t_ = Null;
    bool b_ = false;
    double n_ = 0;
    std::string s_;
    std::vector<Json> a_;
    std::map<std::string, Json> o_;
};

bool load_json_file(const std::string& path, Json& out);
bool save_json_file(const std::string& path, const Json& j);  // atomic (temp + rename)

}  // namespace tv
