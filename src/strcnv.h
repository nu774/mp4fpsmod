#ifndef STRCNV_HPP_INCLUDED
#define STRCNV_HPP_INCLUDED

#ifdef _WIN32
#include <string>

// Conversion between UTF-16 (wchar_t) and UTF-8
std::wstring m2w(const std::string &src);
std::string w2m(const std::wstring &src);
#endif

#endif
