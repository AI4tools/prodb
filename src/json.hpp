// prodb/json.hpp —— 极简 JSON（实现由 json.cpp 提供）
#pragma once
#include <string>
#include <string_view>
#include <vector>
#include <map>
#include <optional>
#include <cstdint>

namespace prodb {

class Json {
public:
    enum class T { Null, Bool, Int, Real, Str, Arr, Obj };

    Json();
    Json(std::nullptr_t);
    Json(bool v);
    Json(int v);
    Json(int64_t v);
    Json(double v);
    Json(std::string v);
    Json(const char* v);

    static Json array();
    static Json object();

    // 容器操作
    Json& operator[](const std::string& key);   // obj：不存在则创建 null
    Json& operator[](size_t idx);               // arr：越界自动扩容
    // 只读访问（const 上下文）：缺失返回静态 Null
    const Json& operator[](const std::string& key) const {
        auto it = obj_.find(key);
        static const Json kNull;
        return it == obj_.end() ? kNull : it->second;
    }
    const Json& operator[](size_t idx) const {
        static const Json kNull;
        return idx < arr_.size() ? arr_[idx] : kNull;
    }
    void  push(Json v);                         // arr（非数组时先转数组）
    void  set(const std::string& key, Json v);  // obj
    bool  has(const std::string& key) const;
    size_t size() const;

    // 类型
    T type() const;
    bool is_null() const; bool is_obj() const; bool is_arr() const;
    bool is_str() const;  bool is_num() const;

    // 取值（类型不符返回默认值）
    std::string as_str(std::string def = "") const;
    int64_t     as_int(int64_t def = 0) const;
    double      as_double(double def = 0) const;
    bool        as_bool(bool def = false) const;

    // 遍历
    const std::map<std::string, Json>& items() const;   // obj
    const std::vector<Json>&           elems() const;   // arr

    // 序列化：indent < 0 紧凑单行；>=0 美化
    std::string dump(int indent = -1) const;

    // 解析失败返回 nullopt，err 可选接收原因
    static std::optional<Json> parse(std::string_view text, std::string* err = nullptr);

private:
    T type_ = T::Null;
    bool b_ = false;
    int64_t i_ = 0;
    double d_ = 0.0;
    std::string s_;
    std::vector<Json> arr_;
    std::map<std::string, Json> obj_;

    void dump_to(std::string& out, int indent, int depth) const;
};

} // namespace prodb
