#pragma once

#include <cctype>
#include <string>
#include <string_view>

namespace qq::http {

inline std::string_view queryValue(std::string_view url, std::string_view name)
{
    const auto query = url.find('?');
    if (query == std::string_view::npos) return {};
    url.remove_prefix(query + 1);
    const auto fragment = url.find('#');
    if (fragment != std::string_view::npos) url = url.substr(0, fragment);
    while (!url.empty()) {
        const auto end = url.find('&');
        const auto entry = url.substr(0, end);
        const auto equals = entry.find('=');
        if (equals != std::string_view::npos && entry.substr(0, equals) == name) {
            return entry.substr(equals + 1);
        }
        if (end == std::string_view::npos) break;
        url.remove_prefix(end + 1);
    }
    return {};
}

inline std::string headerValue(std::string_view headers, std::string_view name)
{
    std::size_t start = 0;
    while (start < headers.size()) {
        const auto end = headers.find('\n', start);
        const auto line = headers.substr(
            start, (end == std::string_view::npos ? headers.size() : end) - start);
        const auto colon = line.find(':');
        if (colon == name.size()) {
            bool matches = true;
            for (std::size_t i = 0; i < name.size(); ++i) {
                if (std::tolower(static_cast<unsigned char>(line[i]))
                    != std::tolower(static_cast<unsigned char>(name[i]))) {
                    matches = false;
                    break;
                }
            }
            if (matches) {
                auto value = line.substr(colon + 1);
                const auto first = value.find_first_not_of(" \t");
                if (first == std::string_view::npos) return {};
                const auto last = value.find_last_not_of(" \t\r");
                return std::string(value.substr(first, last - first + 1));
            }
        }
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return {};
}

inline std::string replaceQueryParameter(std::string url, std::string_view name,
                                         std::string_view parameter)
{
    if (parameter.empty()) return url;
    if (parameter.front() == '?' || parameter.front() == '&') parameter.remove_prefix(1);
    if (parameter.empty()) return url;
    const auto fragmentPos = url.find('#');
    const std::string fragment = fragmentPos == std::string::npos
        ? std::string{} : url.substr(fragmentPos);
    if (fragmentPos != std::string::npos) url.resize(fragmentPos);
    const auto query = url.find('?');
    std::string result = url.substr(0, query);
    if (query != std::string::npos) {
        std::string_view entries(url.data() + query + 1, url.size() - query - 1);
        while (!entries.empty()) {
            const auto end = entries.find('&');
            const auto entry = entries.substr(0, end);
            const auto equals = entry.find('=');
            if (!entry.empty() && entry.substr(0, equals) != name) {
                result += result.find('?') == std::string::npos ? '?' : '&';
                result.append(entry);
            }
            if (end == std::string_view::npos) break;
            entries.remove_prefix(end + 1);
        }
    }
    result += result.find('?') == std::string::npos ? '?' : '&';
    result.append(parameter);
    return result + fragment;
}

} // namespace qq::http
