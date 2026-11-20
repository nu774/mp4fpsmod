#ifdef _WIN32
#include <windows.h>
#include <stdexcept>
#include "strcnv.h"

std::wstring m2w(const std::string &src)
{
    if (src.empty())
        return std::wstring();
    int len = MultiByteToWideChar(CP_UTF8, 0, src.data(),
                                  static_cast<int>(src.size()), 0, 0);
    if (len <= 0)
        throw std::runtime_error("UTF-8 to UTF-16 conversion failed");
    std::wstring dst(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, src.data(),
                        static_cast<int>(src.size()), &dst[0], len);
    return dst;
}

std::string w2m(const std::wstring &src)
{
    if (src.empty())
        return std::string();
    int len = WideCharToMultiByte(CP_UTF8, 0, src.data(),
                                  static_cast<int>(src.size()), 0, 0, 0, 0);
    if (len <= 0)
        throw std::runtime_error("UTF-16 to UTF-8 conversion failed");
    std::string dst(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, src.data(),
                        static_cast<int>(src.size()), &dst[0], len, 0, 0);
    return dst;
}
#endif
