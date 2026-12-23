// SPDX-License-Identifier: GPL-3.0-or-later
// A RomFS image (fs/romfs.h has the layout) put together from single files, which are read in place.
// Original NEXUS code.
#pragma once
#include <map>
#include <string>

#include "fs/storage.h"

namespace nexus::fs {
// files: paths "/dir/file" in the RomFS. Null: names or tables too large.
StoragePtr BuildRomFs(const std::map<std::string, StoragePtr>& files);
} // namespace nexus::fs
