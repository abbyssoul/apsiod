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

#include <kvic/kvic.hpp>

#include <solace/output_utils.hpp>

#include <algorithm>
#include <ostream>

using namespace Solace;
using namespace apsiod;


namespace {

constexpr auto kProtocolTLS = atom("tls");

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
	{"tls-certificate", &TlsFiles::certificate, true}, {"tls-key", &TlsFiles::key, true},
	{"tls-user-ca", &TlsFiles::userAuthorities, true}, {"tls-user-domain", &TlsFiles::userDomain, false},
	{"tls-revoked", &TlsFiles::revoked, true},		   {"tls-pinned-keys", &TlsFiles::pinnedKeys, true},
};


uint32
lineOf(StringView text, char const* position) noexcept {
	return 1 + static_cast<uint32>(std::count(text.begin(), position, '\n'));
}

bool
isBlank(char c) noexcept {
	return c == ' ' || c == '\t';
}

/// The first line that begins with the separator. A parser that skips it would hide a mistake.
Optional<uint32>
findEmptyKey(StringView text) noexcept {
	auto isLineStart = true;
	for (auto const& c : text) {
		if (isLineStart && c == ':') {
			return lineOf(text, &c);
		}
		isLineStart = c == '\n' || (isLineStart && (isBlank(c) || c == '\r'));
	}

	return none;
}

/// Whether a value was cut by a comment that begins in the middle of a word, such as in "/srv/a#b".
bool
isCutShort(StringView text, StringView value) noexcept {
	auto const end = value.data() + value.size();

	return !value.empty() && end != text.data() + text.size() && *end == Comment[0];
}

bool
isAbsolutePath(StringView path) noexcept {
	return path.startsWith('/');
}

/// Whether a path is that of a home directory, or in it.
bool
isInHome(StringView path) noexcept {
	return path.equals("~") || path.startsWith("~/");
}

/// Whether a name can be that of a file in the root directory.
bool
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
			return readNumber(key, uint16{1}, std::numeric_limits<uint16>::max(), config.maxClients);
		}
		if (key.equals("memory-mib")) {
			return readNumber(key, MinMemoryMiB, MaxMemoryMiB, config.memoryMiB);
		}
		if (key.equals("file-threads")) {
			return readNumber(key, uint16{0}, MaxThreads, config.fileThreads);
		}
		if (key.equals("send-threads")) {
			return readNumber(key, uint16{0}, MaxThreads, config.sendThreads);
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
		if (protocol == kProtocolTLS) {
			if ((*endpoint).service.empty()) {
				return "the port is missing";
			}
		} else if (protocol != kProtocolUnix) {
			return "it has to be tls:<address>:<port>, unix:<path> or systemd";
		} else if (!isAbsolutePath((*endpoint).address)) {
			return "the path of a socket has to be absolute";
		}

		return config.endpoints.add(*endpoint) ? StringLiteral{} : StringLiteral{"there are too many"};
	}

	StringLiteral readShare(StringView value) noexcept {
		auto const nameEnd	= std::find_if(value.begin(), value.end(), isBlank);
		auto const nameSize = static_cast<StringView::size_type>(nameEnd - value.begin());
		auto const share	= Share{value.substring(0, nameSize), value.substring(nameSize).trim()};

		if (!isFileName(share.name)) {
			return "it has to begin with a name, which can not have a '/'";
		}
		if (!isAbsolutePath(share.directory) && !isInHome(share.directory)) {
			return "it has to be a name and an absolute path";
		}
		for (auto const& other : config.shares) {
			if (other.name.equals(share.name)) {
				return "another one has the same name";
			}
		}

		return config.shares.add(share) ? StringLiteral{} : StringLiteral{"there are too many"};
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

	/// @param dest A number, or an optional one.
	template <typename T, typename Dest>
	StringLiteral readNumber(StringView key, T min, T max, Dest& dest) const noexcept {
		auto const number = source.getAs<T>(key);
		if (!number || *number < min || *number > max) {
			return "it is not a number in the valid range";
		}
		dest = *number;

		return {};
	}

	kvic::Config source;
	Config		 config{};
};


bool
canRepeat(StringView key) noexcept {
	return key.equals("listen") || key.equals("share");
}


/// Check that the files for TLS fit to each other.
Optional<Problem>
findMismatch(TlsFiles const& tls) noexcept {
	if (tls.certificate.empty()) {
		return Problem{0, "tls-certificate", "a tls endpoint needs it"};
	}
	if (tls.key.empty()) {
		return Problem{0, "tls-key", "a tls endpoint needs it"};
	}
	if (tls.userAuthorities.empty() && tls.pinnedKeys.empty()) {
		return Problem{0, "tls-user-ca", "a tls endpoint needs it, or tls-pinned-keys"};
	}
	if (tls.userAuthorities.empty() != tls.userDomain.empty()) {
		return Problem{0, "tls-user-domain", "it and tls-user-ca need each other"};
	}
	if (tls.userAuthorities.empty() && !tls.revoked.empty()) {
		return Problem{0, "tls-revoked", "it has no effect without tls-user-ca"};
	}

	return none;
}


/// Check that settings fit to each other. @return What does not, or none.
Optional<Problem>
findMismatch(Config const& config) noexcept {
	auto hasTls	 = false;
	auto hasUnix = config.usesSystemdSocket;
	for (auto const& endpoint : config.endpoints) {
		(endpoint.protocol == kProtocolTLS ? hasTls : hasUnix) = true;
	}

	if (!hasTls && !hasUnix) {
		return Problem{0, "listen", "it is missing: there is no default"};
	}
	if (config.isGateway() && !config.shares.empty()) {
		return Problem{0, "forward", "it can not be used with 'share': the daemons of the users have those"};
	}
	if (config.isGateway() && hasUnix) {
		return Problem{0, "forward", "it can only be used with tls endpoints"};
	}
	if (!config.isGateway() && config.shares.empty()) {
		return Problem{0, "share", "it is missing: there is nothing to serve"};
	}

	if (config.isGateway() && config.fileThreads) {
		return Problem{0, "file-threads", "it has no effect with 'forward': set it for the daemons of the users"};
	}
	if (config.isGateway() && config.sendThreads) {
		return Problem{0, "send-threads", "it has no effect with 'forward': set it for the daemons of the users"};
	}

	auto const acceptsUnix = config.acceptsLocalUsers || config.acceptsGateway;
	if (!config.acceptsCertificates && !acceptsUnix) {
		return Problem{0, "auth", "it is missing: there is no default"};
	}
	if (hasTls != config.acceptsCertificates) {
		return Problem{0, "auth",
					   hasTls ? StringLiteral{"a tls endpoint needs 'certificate'"}
							  : StringLiteral{"'certificate' needs a tls endpoint"}};
	}
	if (hasUnix != acceptsUnix) {
		return Problem{0, "auth",
					   hasUnix ? StringLiteral{"a unix or systemd endpoint needs 'local' or 'gateway'"}
							   : StringLiteral{"'local' and 'gateway' need a unix or systemd endpoint"}};
	}
	if (config.acceptsGateway == config.gatewayUser.empty()) {
		return Problem{0, "gateway-user", "it and 'auth: gateway' need each other"};
	}

	if (hasTls && !hasUnix && config.usesKernelTls && !*config.usesKernelTls && config.sendThreads
		&& *config.sendThreads > 0) {
		return Problem{0, "send-threads", "it has no effect with 'tls-kernel: no'"};
	}

	if (hasTls) {
		return findMismatch(config.tls);
	}
	for (auto const& setting : TlsSettings) {
		if (!(config.tls.*setting.member).empty()) {
			return Problem{0, setting.key, "it has no effect without a tls endpoint"};
		}
	}
	if (config.usesKernelTls) {
		return Problem{0, "tls-kernel", "it has no effect without a tls endpoint"};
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

	auto reader = Reader{*parsed, {}};
	for (auto entry = (*parsed).begin(); entry != (*parsed).end(); ++entry) {
		auto const [key, value] = *entry;
		auto const line			= lineOf(text, key.data());
		if (value.empty()) {
			return Problem{line, key, "it has no value"};
		}
		if (isCutShort(text, value)) {
			return Problem{line, key, "a comment needs a space before the '#', and a value can not have one"};
		}

		if (!canRepeat(key)) {
			for (auto earlier = (*parsed).begin(); (*earlier).key.data() != key.data(); ++earlier) {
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

	return Ok(mv(reader.config));
}
