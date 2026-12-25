// SPDX-FileCopyrightText: Copyright 2026 Headchii
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/headchi_program_learn.h"
#include "video_core/headchi_program_store.h"

namespace Headchii::ProgramLearn {

Store& Instance() {
    static Store store;
    return store;
}

void Open(const std::filesystem::path& path) {
    if (Mode() != 0) {
        Instance().Open(path);
    }
}

void Close() {
    if (Mode() != 0) {
        Instance().Close();
    }
}

} // namespace Headchii::ProgramLearn
