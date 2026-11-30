// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "progress.hpp"
#include <string_view>
namespace whj2 {
struct CgEntry {std::string thumbnail;std::vector<std::string> files;};
class CgCatalog {
 std::vector<CgEntry> entries;
 std::set<std::string,std::less<>> files;
public:
 explicit CgCatalog(qlie::Assets&,bool extendedRoots=false);
 const std::vector<CgEntry>&items()const{return entries;}
 bool contains(std::string_view path)const{return files.find(path)!=files.end();}
 bool unlocked(size_t index,const Progress&progress)const;
};
}
