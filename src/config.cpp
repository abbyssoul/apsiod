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
#include "config.hpp"

#include <apsio/server.hpp>
#include <kvic/kvic.hpp>

#include <solace/output_utils.hpp>

#include <algorithm>
#include <charconv>
#include <concepts>
#include <format>
#include <limits>
#include <ostream>

using namespace Solace;
using namespace apsiod;


namespace {

constexpr StringLiteral Comment{"#"};

/// Largest amount of memory for messages, 1 TiB: a larger number is a mistake.
constexpr uint32 MaxMemoryMiB = 1024 * 1024;

/// A client that sends large messages needs up to this much, so less memory is of no use.
constexpr uint32 MinMemoryMiB = 16;

/// Most threads of one kind. More of them than this wait for each other, not for disks.
constexpr uint16 MaxThreads = 256;

/// Setting of one text.
struct TextSetting {
	StringLiteral key;
	StringView TlsFiles::* member{nullptr};
	bool				   isPath{true};
};

constexpr TextSetting TlsSettings[] = {
	{"tls-certificate", &TlsFiles::certificate, true},
	{"tls-key", &TlsFiles::key, true},
	{"tls-user-ca", &TlsFiles::userAuthorities, true},
	{"tls-user-domain", &TlsFiles::userDomain, false},
	{"tls-revoked", &TlsFiles::revoked, true},
	{"tls-pinned-keys", &TlsFiles::pinnedKeys, true},
};


/// Name of a level of the log.
struct LevelName {
	StringLiteral	name;
	apsio::LogLevel level;
};

constexpr LevelName LogLevels[] = {
	{"error", apsio::LogLevel::Failure},
	{"warning", apsio::LogLevel::Warning},
	{"info", apsio::LogLevel::Info},
	{"debug", apsio::LogLevel::Debug},
};


uint32
countLines(char const* from, char const* to) noexcept {
	return static_cast<uint32>(std::ranges::count(from, to, '\n'));
}

constexpr bool
isBlank(char c) noexcept {
	return c == ' ' || c == '\t';
}

/// The first line that begins with the separator. A parser that skips it would hide a mistake.
Optional<uint32>
findEmptyKey(StringView text) noexcept {
	auto isLineStart = true;
	for (auto const& c : text) {
		if (isLineStart && c == ':') {
			return 1 + countLines(text.begin(), &c);
		}
		isLineStart = c == '\n' || (isLineStart && (isBlank(c) || c == '\r'));
	}

	return none;
}

/// Whether a value was cut by a comment that begins in the middle of a word, such as in "/srv/a#b".
constexpr bool
isCutShort(StringView text, StringView value) noexcept {
	auto const end = value.data() + value.size();

	return !value.empty() && end != text.data() + text.size() && *end == Comment[0];
}

constexpr bool
isAbsolutePath(StringView path) noexcept {
	return path.startsWith('/');
}

/// Whether a path is that of a home directory, or in it.
bool
isInHome(StringView path) noexcept {
	return path.equals("~") || path.startsWith("~/");
}

/// Whether a name can be that of a file in the root directory.
constexpr bool
isFileName(StringView name) noexcept {
	return !name.empty() && !name.contains('/') && !name.equals(".") && !name.equals("..");
}


/// Settings read so far.
struct Reader {
	/// @return What is wrong with a setting, or an empty text.
	StringLiteral read(StringView key, StringView value) noexcept {
		if (key.equals("listen")) {
			return readEndpoint(value);
		}
		if (key.equals("share")) {
			return readShare(value);
		}
		if (key.equals("auth")) {
			return readAuth(value);
		}
		if (key.equals("gateway-user")) {
			config.gatewayUser = value;
			return {};
		}
		if (key.equals("forward")) {
			if (!isAbsolutePath(value)) {
				return "it has to be an absolute path";
			}
			config.forwardTo = value;
			return {};
		}
		if (key.equals("max-clients")) {
			return readNumber(value, uint32{1}, Config::MostClients, config.maxClients);
		}
		if (key.equals("max-clients-per-user")) {
			return readNumber(value, uint32{1}, Config::MostClients, config.maxClientsPerUser);
		}
		if (key.equals("memory-mib")) {
			return readNumber(value, MinMemoryMiB, MaxMemoryMiB, config.memoryMiB);
		}
		if (key.equals("reserve-mib")) {
			return readNumber(value, uint32{0}, MaxMemoryMiB, config.reserveMiB);
		}
		if (key.equals("file-threads")) {
			return readNumber(value, uint16{0}, MaxThreads, config.fileThreads);
		}
		if (key.equals("send-threads")) {
			return readNumber(value, uint16{0}, MaxThreads, config.sendThreads);
		}
		if (key.equals("log-level")) {
			return readLevel(value);
		}
		if (key.equals("telemetry")) {
			return readCollector(value);
		}
		if (key.equals("telemetry-interval")) {
			return readNumber(value, uint16{1}, Collector::MaxInterval, config.telemetryInterval);
		}
		if (key.equals("tls-kernel")) {
			auto const isYes = value.equals("yes");
			if (!isYes && !value.equals("no")) {
				return "it has to be yes or no";
			}
			config.usesKernelTls = isYes;
			return {};
		}

		for (auto const& setting : TlsSettings) {
			if (key.equals(setting.key)) {
				if (setting.isPath && !isAbsolutePath(value)) {
					return "it has to be an absolute path";
				}
				config.tls.*setting.member = value;
				return {};
			}
		}

		return "there is no such setting";
	}

	StringLiteral readEndpoint(StringView value) noexcept {
		if (value.equals("systemd")) {
			if (config.usesSystemdSocket) {
				return "it is given twice";
			}
			config.usesSystemdSocket = true;
			return {};
		}

		auto const endpoint = tryParseDialString(value);
		if (!endpoint || (*endpoint).address.empty()) {
			return "it has to be tls:<address>:<port>, unix:<path> or systemd";
		}

		auto const protocol = (*endpoint).protocol;
		if (protocol == kProtocolTCP) {
			return "tcp has no encryption: use tls";
		}
		if (protocol == apsio::kProtocolTLS) {
			if ((*endpoint).service.empty()) {
				return "the port is missing";
			}
		} else if (protocol != kProtocolUnix) {
			return "it has to be tls:<address>:<port>, unix:<path> or systemd";
		} else if (!isAbsolutePath((*endpoint).address)) {
			return "the path of a socket has to be absolute";
		}

		return config.endpoints.push_back(*endpoint) ? StringLiteral{} : StringLiteral{"there are too many"};
	}

	StringLiteral readShare(StringView value) noexcept {
		auto const nameEnd	= std::ranges::find_if(value, isBlank);
		auto const nameSize = static_cast<StringView::size_type>(nameEnd - value.begin());
		auto const share	= Share{value.substring(0, nameSize), value.substring(nameSize).trim()};

		if (!isFileName(share.name)) {
			return "it has to begin with a name, which can not have a '/'";
		}
		if (!isAbsolutePath(share.directory) && !isInHome(share.directory)) {
			return "it has to be a name and an absolute path";
		}
		if (std::ranges::contains(config.shares, share.name, &Share::name)) {
			return "another one has the same name";
		}

		return config.shares.push_back(share) ? StringLiteral{} : StringLiteral{"there are too many"};
	}

	StringLiteral readAuth(StringView value) noexcept {
		auto problem = StringLiteral{};
		value.split(',', [&](StringView item) {
			auto const mechanism = item.trim();
			if (mechanism.equals("certificate")) {
				config.acceptsCertificates = true;
			} else if (mechanism.equals("local")) {
				config.acceptsLocalUsers = true;
			} else if (mechanism.equals("gateway")) {
				config.acceptsGateway = true;
			} else {
				problem = "the mechanisms are: certificate, local, gateway";
			}
		});

		return problem;
	}

	StringLiteral readLevel(StringView value) noexcept {
		for (auto const& level : LogLevels) {
			if (value.equals(level.name)) {
				config.logLevel = level.level;
				return {};
			}
		}

		return "it has to be error, warning, info or debug";
	}

	StringLiteral readCollector(StringView value) noexcept {
		constexpr auto Reason = StringLiteral{"it has to be http:// and an address of this computer, such as "
											  "http://127.0.0.1:4318"};
		constexpr auto Scheme	= StringLiteral{"http://"};
		constexpr auto Loopback = StringLiteral{"[::1]"};
		if (!value.startsWith(Scheme)) {
			return Reason;
		}

		auto	   rest		 = value.substring(Scheme.size());
		auto	   collector = Collector{};
		auto const isIPv6	 = rest.startsWith(Loopback);
		if (isIPv6) {
			collector.isIPv6 = true;
			rest			 = rest.substring(Loopback.size());
		} else {
			for (auto i = 0; i < 4; ++i) {
				auto part = byte{0};
				auto const [ptr, ec] = std::from_chars(rest.begin(), rest.end(), part);
				if (ec != std::errc{} || (i == 0 && part != 127)) {
					return Reason;
				}
				collector.address = (collector.address << 8) | part;
				rest			  = rest.substring(static_cast<StringView::size_type>(ptr - rest.begin()));
				if (i < 3) {
					if (!rest.startsWith('.')) {
						return Reason;
					}
					rest = rest.substring(1);
				}
			}
		}
		if (!rest.empty()) {
			if (!rest.startsWith(':')
				|| !readNumber(rest.substring(1), uint16{1}, std::numeric_limits<uint16>::max(), collector.port).empty()) {
				return Reason;
			}
		}

		config.telemetry = collector;
		return {};
	}

	/// @param dest A number, or an optional one.
	template <std::unsigned_integral T, typename Dest>
	static StringLiteral readNumber(StringView value, T min, T max, Dest& dest) noexcept {
		T number = 0;
		auto const* const end = value.data() + value.size();
		auto const [ptr, ec] = std::from_chars(value.data(), end, number);
		if (ec != std::errc{} || ptr != end || number < min || number > max) {
			return "it is not a number in the valid range";
		}
		dest = number;

		return {};
	}

	Config config{};
};


bool
canRepeat(StringView key) noexcept {
	return key.equals("listen") || key.equals("share");
}


/// Check that the files for TLS fit to each other.
Optional<Problem>
findMismatch(TlsFiles const& tls) noexcept {
	if (tls.certificate.empty()) {
		return Problem{.key = "tls-certificate", .reason = "a tls endpoint needs it"};
	}
	if (tls.key.empty()) {
		return Problem{.key = "tls-key", .reason = "a tls endpoint needs it"};
	}
	if (tls.userAuthorities.empty() && tls.pinnedKeys.empty()) {
		return Problem{.key = "tls-user-ca", .reason = "a tls endpoint needs it, or tls-pinned-keys"};
	}
	if (tls.userAuthorities.empty() != tls.userDomain.empty()) {
		return Problem{.key = "tls-user-domain", .reason = "it and tls-user-ca need each other"};
	}
	if (tls.userAuthorities.empty() && !tls.revoked.empty()) {
		return Problem{.key = "tls-revoked", .reason = "it has no effect without tls-user-ca"};
	}

	return none;
}


/// Check that settings fit to each other. @return What does not, or none.
Optional<Problem>
findMismatch(Config const& config) noexcept {
	auto hasTls	 = false;
	auto hasUnix = config.usesSystemdSocket;
	for (auto const& endpoint : config.endpoints) {
		(endpoint.protocol == apsio::kProtocolTLS ? hasTls : hasUnix) = true;
	}

	if (!hasTls && !hasUnix) {
		return Problem{.key = "listen", .reason = "it is missing: there is no default"};
	}
	if (config.isGateway() && !config.shares.empty()) {
		return Problem{.key = "forward", .reason = "it can not be used with 'share': the daemons of the users have those"};
	}
	if (config.isGateway() && hasUnix) {
		return Problem{.key = "forward", .reason = "it can only be used with tls endpoints"};
	}
	if (!config.isGateway() && config.shares.empty()) {
		return Problem{.key = "share", .reason = "it is missing: there is nothing to serve"};
	}

	if (config.isGateway() && config.fileThreads) {
		return Problem{.key = "file-threads",
					   .reason = "it has no effect with 'forward': set it for the daemons of the users"};
	}
	if (config.isGateway() && config.sendThreads) {
		return Problem{.key = "send-threads",
					   .reason = "it has no effect with 'forward': set it for the daemons of the users"};
	}

	if (config.maxClientsPerUser && !config.isGateway()) {
		return Problem{.key	   = "max-clients-per-user",
					   .reason = "it has no effect without 'forward': there is one user"};
	}
	if (config.maxClientsPerUser && *config.maxClientsPerUser > config.maxClients) {
		return Problem{.key = "max-clients-per-user", .reason = "it has no effect if it is more than 'max-clients'"};
	}

	if (config.telemetryInterval && !config.telemetry) {
		return Problem{.key = "telemetry-interval", .reason = "it has no effect without 'telemetry'"};
	}

	auto const acceptsUnix = config.acceptsLocalUsers || config.acceptsGateway;
	if (!config.acceptsCertificates && !acceptsUnix) {
		return Problem{.key = "auth", .reason = "it is missing: there is no default"};
	}
	if (hasTls != config.acceptsCertificates) {
		return Problem{.key = "auth",
					   .reason = hasTls ? StringLiteral{"a tls endpoint needs 'certificate'"}
										: StringLiteral{"'certificate' needs a tls endpoint"}};
	}
	if (hasUnix != acceptsUnix) {
		return Problem{.key = "auth",
					   .reason = hasUnix ? StringLiteral{"a unix or systemd endpoint needs 'local' or 'gateway'"}
										 : StringLiteral{"'local' and 'gateway' need a unix or systemd endpoint"}};
	}
	if (config.acceptsGateway == config.gatewayUser.empty()) {
		return Problem{.key = "gateway-user", .reason = "it and 'auth: gateway' need each other"};
	}

	if (hasTls) {
		return findMismatch(config.tls);
	}
	for (auto const& setting : TlsSettings) {
		if (!(config.tls.*setting.member).empty()) {
			return Problem{.key = setting.key, .reason = "it has no effect without a tls endpoint"};
		}
	}
	if (config.usesKernelTls) {
		return Problem{.key = "tls-kernel", .reason = "it has no effect without a tls endpoint"};
	}

	return none;
}

}  // anonymous namespace


std::ostream&
apsiod::operator<< (std::ostream& out, Problem const& problem) {
	if (problem.line != 0) {
		out << "line " << problem.line << ": ";
	}
	if (!problem.key.empty()) {
		out << '\'' << problem.key << "': ";
	}

	return out << problem.reason;
}


std::string
Collector::name() const {
	if (isIPv6) {
		return std::format("[::1]:{}", port);
	}

	return std::format("{}.{}.{}.{}:{}", address >> 24, (address >> 16) & 0xff, (address >> 8) & 0xff, address & 0xff,
					   port);
}


uint32
Config::mostClientsPerUser() const noexcept {
	if (!isGateway()) {
		return 0;
	}
	return maxClientsPerUser ? *maxClientsPerUser : std::max(maxClients / 4, uint32{1});
}


Result<Config, Problem>
apsiod::parseConfig(StringView text) noexcept {
	if (text.contains('\0')) {  // It would end a path early
		return Problem{0, {}, "it is not a text file"};
	}
	if (auto const line = findEmptyKey(text)) {
		return Problem{*line, {}, "there is no name before the ':'"};
	}

	auto parsed = kvic::parseConfigDetailed(text, kvic::Syntax{":", "\n", Comment});
	if (!parsed) {
		auto const& position = parsed.getError().position;
		return Problem{position ? (*position).recordIndex + 1 : 0, {}, "it has to be <name>: <value>"};
	}

	auto		reader = Reader{};
	auto const* cursor = text.begin();
	auto		line   = uint32{1};
	for (auto entry = (*parsed).begin(); entry != (*parsed).end(); ++entry) {
		auto const [key, value] = *entry;
		line += countLines(cursor, key.data());
		cursor = key.data();
		if (value.empty()) {
			return Problem{line, key, "it has no value"};
		}
		if (isCutShort(text, value)) {
			return Problem{line, key, "a comment needs a space before the '#', and a value can not have one"};
		}

		if (!canRepeat(key)) {
			for (auto earlier = (*parsed).begin(); earlier != entry; ++earlier) {
				if ((*earlier).key.equals(key)) {
					return Problem{line, key, "it is given twice"};
				}
			}
		}

		auto const reason = reader.read(key, value);
		if (!reason.empty()) {
			return Problem{line, key, reason};
		}
	}

	if (auto mismatch = findMismatch(reader.config)) {
		return mv(*mismatch);
	}

	if (reader.config.telemetryInterval) {
		(*reader.config.telemetry).interval = *reader.config.telemetryInterval;
	}

	return Ok(mv(reader.config));
}
