/*
 *  Copyright 2026 Ivan Ryabov
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */
/*******************************************************************************
 * apsiod: service manager
 *	@file		serviceManager.hpp
 *	@brief		Tells systemd what the daemon is doing.
 ******************************************************************************/
#pragma once
#ifndef APSIOD_SERVICEMANAGER_HPP
#define APSIOD_SERVICEMANAGER_HPP

#include <solace/stringView.hpp>


namespace apsiod {

/**
 * Send a message to the service manager that started this process, as sd_notify(3) does. It does nothing if there is
 * none, or if the message can not be sent.
 */
void notifyServiceManager(Solace::StringView message) noexcept;

/// Descriptor of the first socket that a service manager passes.
constexpr int FirstInheritedSocket = 3;

/**
 * Count the sockets that the service manager listens on for this process, as sd_listen_fds(3) does.
 * @return Number of descriptors, from FirstInheritedSocket on. Zero if there are none.
 */
int countInheritedSockets() noexcept;

}  // End of namespace apsiod
#endif  // APSIOD_SERVICEMANAGER_HPP
