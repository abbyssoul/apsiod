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
 * apsiod: configuration file
 *	@file		config.hpp
 *	@brief		What an administrator can set, and how the text of a file becomes that.
 ******************************************************************************/
#pragma once
#ifndef APSIOD_CONFIG_HPP
#define APSIOD_CONFIG_HPP

#include <apsio/log.hpp>

#include <solace/dialstring.hpp>
#include <solace/inplaceVector.hpp>
#include <solace/optional.hpp>
#include <solace/result.hpp>
#include <solace/stringView.hpp>

#include <iosfwd>
#include <string>


namespace apsiod {

/// A directory of this host, and the name that clients attach to.
struct Share {
	Solace::StringView name;
	Solace::StringView directory;  //!< An absolute path, or "~" or "~/..." for the home directory of the user
};


/// Files of TLS endpoints, as absolute paths. Those that are not set are empty.
struct TlsFiles {
	Solace::StringView certificate;
	Solace::StringView key;
	Solace::StringView userAuthorities;
	Solace::StringView userDomain;  //!< Not a file: domain of the email addresses in certificates
	Solace::StringView revoked;
	Solace::StringView pinnedKeys;
};


/// Where metrics are sent. It is not encrypted, so that can only be this computer.
struct Collector {
	/// Port of collectors for OTLP over HTTP, if none is given.
	static constexpr Solace::uint16 DefaultPort = 4318;

	static constexpr Solace::uint16 DefaultInterval = 15;
	static constexpr Solace::uint16 MaxInterval		= 3600;

	bool		   isIPv6{false};  //!< Then the address is ::1
	Solace::uint32 address{0};  //!< IPv4 address from 127.0.0.0/8, the first byte is the highest
	Solace::uint16 port{DefaultPort};
	Solace::uint16 interval{DefaultInterval};  //!< Seconds from one time to the next

	/// Address and port, such as "127.0.0.1:4318".
	std::string name() const;
};


/**
 * Settings of the daemon. All text is a view of what was parsed, and lives as long as that.
 *
 * It either serves the shares to the user that runs it, or is a gateway, which passes the connections of all users to
 * daemons that do.
 */
struct Config {
	static constexpr Solace::uint32 MaxEndpoints = 8;
	static constexpr Solace::uint32 MaxShares	 = 64;
	static constexpr Solace::uint32 MostClients	 = 16 * 1024 * 1024;  //!< That "max-clients" can be

	static constexpr Solace::uint16 DefaultFileThreads = 16;

	Solace::InplaceVector<Solace::DialString, MaxEndpoints> endpoints;
	Solace::InplaceVector<Share, MaxShares>					shares;

	bool usesSystemdSocket{false};  //!< "listen: systemd"

	bool			   acceptsCertificates{false};  //!< "auth: certificate"
	bool			   acceptsLocalUsers{false};  //!< "auth: local"
	bool			   acceptsGateway{false};  //!< "auth: gateway"
	Solace::StringView gatewayUser;  //!< Account that a gateway runs as
	TlsFiles		   tls;

	Solace::Optional<bool> usesKernelTls;  //!< "tls-kernel": yes if it is not given

	Solace::StringView forwardTo;  //!< Directory with a socket for each user, if this is a gateway

	Solace::uint32 maxClients{32};
	Solace::Optional<Solace::uint32> maxClientsPerUser;	 //!< "max-clients-per-user": see mostClientsPerUser
	Solace::uint32 memoryMiB{256};
	Solace::Optional<Solace::uint32> reserveMiB;  //!< "reserve-mib": MemoryGuard::defaultReserve if it is not given

	Solace::Optional<Solace::uint16> fileThreads;  //!< "file-threads": DefaultFileThreads if it is not given
	Solace::Optional<Solace::uint16> sendThreads;  //!< "send-threads": none if it is not given

	apsio::LogLevel logLevel{apsio::LogLevel::Info};

	Solace::Optional<Collector>		 telemetry;	 //!< "telemetry": nothing is measured if it is not given
	Solace::Optional<Solace::uint16> telemetryInterval;	 //!< "telemetry-interval": also in telemetry, if that is given

	bool isGateway() const noexcept { return !forwardTo.empty(); }

	/// Connections that one user can have at a gateway: by default a quarter of all, so that nobody can lock out
	/// others. A daemon that serves files has only one user, and no such limit: 0.
	Solace::uint32 mostClientsPerUser() const noexcept;
};


/// Why a text is not a valid configuration.
struct Problem {
	Solace::uint32		  line{0};  //!< From 1, or 0 if it is not about one line
	Solace::StringView	  key;  //!< Setting it is about, or empty
	Solace::StringLiteral reason;
};

std::ostream& operator<< (std::ostream& out, Problem const& problem);


/**
 * Parse and check a configuration. Everything that would leave a server less protected than its administrator thinks is
 * a problem: an unknown setting, one that has no effect, one that is given twice, or a missing one. Files are not
 * looked at.
 * @param text Text of a configuration file. The result refers to it.
 */
[[nodiscard]]
Solace::Result<Config, Problem> parseConfig(Solace::StringView text) noexcept;

}  // End of namespace apsiod
#endif  // APSIOD_CONFIG_HPP
