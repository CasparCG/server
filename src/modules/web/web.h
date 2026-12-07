/*
 * Copyright 2013 Sveriges Television AB http://casparcg.com/
 * Copyright (c) 2026 CasparCG contributors
 *
 * This file is part of CasparCG (www.casparcg.com).
 *
 * CasparCG is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * CasparCG is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with CasparCG. If not, see <http://www.gnu.org/licenses/>.
 *
 * Author: Robert Nagy, ronag89@gmail.com
 */

#pragma once

#include <core/module_dependencies.h>

#include <functional>
#include <future>
#include <string>
#include <utility>

namespace caspar::web {

inline const std::string REMOVE_MESSAGE_NAME = "CasparCGRemove";
inline const std::string LOG_MESSAGE_NAME    = "CasparCGLog";

bool intercept_command_line(int argc, char** argv);
void init(const core::module_dependencies& dependencies);
void uninit();
bool initialized();

void              invoke(const std::function<void()>& func);
std::future<void> begin_invoke(const std::function<void()>& func);

std::pair<bool, bool> is_gpu_shared_texture_enabled();

} // namespace caspar::web
