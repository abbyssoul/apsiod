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
 * apsiod Unit Test Suite
 * @file: test/test_config.cpp
 *******************************************************************************/
#include "config.hpp"  // Class being tested

#include <solace/output_utils.hpp>

#include <gtest/gtest.h>

#include <fstream>
#include <iterator>
#include <sstream>
#include <string>

using namespace Solace;
using namespace apsiod;


namespace {

/// A valid configuration with both kinds of endpoints
constexpr char kValid[] = "listen: tls:[::]:5640\n"
						  "listen: unix:/run/apsiod/socket\n"
						  "share: home /home/alice\n"
						  "auth: certificate, local\n"
						  "tls-certificate: /etc/server.crt\n"
						  "tls-key: /etc/server.key\n"
						  "tls-user-ca: /etc/users.crt\n"
						  "tls-user-domain: example.org\n";

/// A valid configuration without TLS
constexpr char kLocal[] = "listen: unix:/run/apsiod/socket\n"
						  "share: home /home/alice\n"
						  "auth: local\n";

StringView
view(std::string const& text) {
	return StringView{text.data(), static_cast<StringView::size_type>(text.size())};
}

/// @return What is wrong with a text, as an administrator sees it
std::string
problemOf(std::string const& text) {
	auto const config = parseConfig(view(text));
	if (config) {
		return "none";
	}

	std::ostringstream out;
	out << config.getError();
	return out.str();
}

std::string
without(std::string text, std::string const& line) {
	auto const position = text.find(line);
	if (position == std::string::npos) {
		ADD_FAILURE() << "No such line: " << line;
		return text;
	}
	return text.erase(position, text.find('\n', position) + 1 - position);
}

}  // namespace


TEST(TestConfig, readsAllSettings) {
	auto const text	  = std::string{kValid} + "share: photos  /srv/photos of alice \n"
											  "tls-revoked: /etc/revoked.crl\n"
											  "tls-pinned-keys: /etc/pins\n"
											  "max-clients: 7\n"
											  "memory-mib: 512\n"
											  "reserve-mib: 300\n"
											  "file-threads: 3\n"
											  "send-threads: 5\n"
											  "log-level: debug\n";
	auto const result = parseConfig(view(text));
	ASSERT_TRUE(result.isOk()) << result.getError();

	auto const& config = *result;
	ASSERT_EQ(2U, config.endpoints.size());
	EXPECT_EQ("::", config.endpoints[0].address);
	EXPECT_EQ("5640", config.endpoints[0].service);
	EXPECT_EQ("/run/apsiod/socket", config.endpoints[1].address);

	ASSERT_EQ(2U, config.shares.size());
	EXPECT_EQ("home", config.shares[0].name);
	EXPECT_EQ("/home/alice", config.shares[0].directory);
	EXPECT_EQ("photos", config.shares[1].name);
	EXPECT_EQ("/srv/photos of alice", config.shares[1].directory);

	EXPECT_TRUE(config.acceptsCertificates);
	EXPECT_TRUE(config.acceptsLocalUsers);
	EXPECT_EQ("/etc/server.crt", config.tls.certificate);
	EXPECT_EQ("/etc/server.key", config.tls.key);
	EXPECT_EQ("/etc/users.crt", config.tls.userAuthorities);
	EXPECT_EQ("example.org", config.tls.userDomain);
	EXPECT_EQ("/etc/revoked.crl", config.tls.revoked);
	EXPECT_EQ("/etc/pins", config.tls.pinnedKeys);
	EXPECT_EQ(7U, config.maxClients);
	EXPECT_EQ(512U, config.memoryMiB);
	EXPECT_EQ(300U, *config.reserveMiB);
	EXPECT_EQ(3U, *config.fileThreads);
	EXPECT_EQ(5U, *config.sendThreads);
	EXPECT_EQ(apsio::LogLevel::Debug, config.logLevel);
}


TEST(TestConfig, hasDefaultsForLimitsOnly) {
	auto const result = parseConfig(kLocal);
	ASSERT_TRUE(result.isOk()) << result.getError();

	EXPECT_EQ(32U, (*result).maxClients);
	EXPECT_EQ(256U, (*result).memoryMiB);
	EXPECT_TRUE((*result).reserveMiB.isNone());
	EXPECT_TRUE((*result).fileThreads.isNone());
	EXPECT_TRUE((*result).sendThreads.isNone());
	EXPECT_EQ(apsio::LogLevel::Info, (*result).logLevel);
	EXPECT_FALSE((*result).acceptsCertificates);
}


TEST(TestConfig, examplesAreValid) {
	for (auto const* name : {"example.conf", "gateway.conf", "users.conf"}) {
		std::ifstream file{std::string{APSIOD_EXAMPLES} + name};
		ASSERT_TRUE(file.is_open()) << name;
		auto const text = std::string{std::istreambuf_iterator<char>{file}, {}};

		EXPECT_EQ("none", problemOf(text)) << name;
	}
}


TEST(TestConfig, readsGateway) {
	auto const text = without(without(without(kValid, "listen: unix"), "share"), "auth") +
			"auth: certificate\nforward: /run/users\n";
	auto const result = parseConfig(view(text));
	ASSERT_TRUE(result.isOk()) << result.getError();
	EXPECT_TRUE((*result).isGateway());
	EXPECT_EQ("/run/users", (*result).forwardTo);

	EXPECT_EQ("'forward': it can not be used with 'share': the daemons of the users have those",
			  problemOf(text + "share: a /b\n"));
	EXPECT_EQ("'forward': it can only be used with tls endpoints", problemOf(text + "listen: unix:/s\n"));
	EXPECT_EQ("'forward': it can only be used with tls endpoints", problemOf(text + "listen: systemd\n"));
	EXPECT_EQ("line 7: 'forward': it has to be an absolute path",
			  problemOf(without(text, "forward") + "forward: users\n"));
}


TEST(TestConfig, readsServerBehindGateway) {
	auto const text = std::string{"listen: systemd\nshare: home ~\nshare: music ~/Music\nauth: gateway\n"};
	auto const all = text + "gateway-user: apsiod\n";
	auto const result = parseConfig(view(all));
	ASSERT_TRUE(result.isOk()) << result.getError();
	EXPECT_TRUE((*result).usesSystemdSocket);
	EXPECT_TRUE((*result).endpoints.empty());
	EXPECT_TRUE((*result).acceptsGateway);
	EXPECT_FALSE((*result).acceptsLocalUsers);
	EXPECT_FALSE((*result).isGateway());
	EXPECT_EQ("apsiod", (*result).gatewayUser);
	EXPECT_EQ("~", (*result).shares[0].directory);
	EXPECT_EQ("~/Music", (*result).shares[1].directory);

	auto const mismatch = "'gateway-user': it and 'auth: gateway' need each other";
	EXPECT_EQ(mismatch, problemOf(text));
	EXPECT_EQ(mismatch, problemOf(std::string{kLocal} + "gateway-user: apsiod\n"));
	EXPECT_EQ("line 6: 'listen': it is given twice", problemOf(all + "listen: systemd\n"));
	EXPECT_EQ("line 6: 'share': it has to be a name and an absolute path", problemOf(all + "share: x ~bob\n"));
}


TEST(TestConfig, ignoresCommentsAndBlankLines) {
	EXPECT_EQ("none", problemOf(std::string{"# About: this\n\n   \n"} + kLocal + "max-clients: 3 # few\n#"));
}


TEST(TestConfig, acceptsWindowsLineEnds) {
	EXPECT_EQ("none", problemOf("listen: unix:/s\r\nshare: a /b\r\n\r\nauth: local\r\n"));

	auto const text	  = std::string{"listen: unix:/s\r\nshare: a /b\r\nauth: local\r\n"};
	auto const result = parseConfig(view(text));
	ASSERT_TRUE(result.isOk());
	EXPECT_EQ("/b", (*result).shares[0].directory);
}


TEST(TestConfig, settingsAreRequired) {
	EXPECT_EQ("'listen': it is missing: there is no default", problemOf(""));
	EXPECT_EQ("'share': it is missing: there is nothing to serve", problemOf(without(kLocal, "share")));
	EXPECT_EQ("'auth': it is missing: there is no default", problemOf(without(kLocal, "auth")));
	EXPECT_EQ("'tls-certificate': a tls endpoint needs it", problemOf(without(kValid, "tls-certificate")));
	EXPECT_EQ("'tls-key': a tls endpoint needs it", problemOf(without(kValid, "tls-key")));
}


TEST(TestConfig, tlsNeedsToKnowUsers) {
	auto const nobody = without(without(kValid, "tls-user-ca"), "tls-user-domain");
	EXPECT_EQ("'tls-user-ca': a tls endpoint needs it, or tls-pinned-keys", problemOf(nobody));
	EXPECT_EQ("none", problemOf(nobody + "tls-pinned-keys: /pins\n"));
	EXPECT_EQ("'tls-revoked': it has no effect without tls-user-ca",
			  problemOf(nobody + "tls-pinned-keys: /pins\ntls-revoked: /crl\n"));

	auto const mismatch = "'tls-user-domain': it and tls-user-ca need each other";
	EXPECT_EQ(mismatch, problemOf(without(kValid, "tls-user-domain")));
	EXPECT_EQ(mismatch, problemOf(without(kValid, "tls-user-ca") + "tls-pinned-keys: /pins\n"));
}


TEST(TestConfig, authFitsEndpoints) {
	auto const tlsOnly	= without(kValid, "listen: unix");
	auto const unixOnly = without(kValid, "listen: tls");
	EXPECT_EQ("'auth': 'local' and 'gateway' need a unix or systemd endpoint", problemOf(tlsOnly));
	EXPECT_EQ("'auth': 'certificate' needs a tls endpoint", problemOf(unixOnly));

	EXPECT_EQ("'auth': a unix or systemd endpoint needs 'local' or 'gateway'",
			  problemOf(without(kValid, "auth") + "auth: certificate\n"));
	EXPECT_EQ("'auth': a tls endpoint needs 'certificate'", problemOf(without(kValid, "auth") + "auth: local\n"));
}


TEST(TestConfig, tlsSettingsNeedEndpoint) {
	EXPECT_EQ("'tls-key': it has no effect without a tls endpoint", problemOf(std::string{kLocal} + "tls-key: /key\n"));
	EXPECT_EQ("'tls-user-domain': it has no effect without a tls endpoint",
			  problemOf(std::string{kLocal} + "tls-user-domain: example.org\n"));
}


TEST(TestConfig, kernelTlsCanBeTurnedOff) {
	EXPECT_FALSE((*parseConfig(kValid)).usesKernelTls.isSome());
	for (auto const isUsed : {true, false}) {
		auto const text	  = std::string{kValid} + "tls-kernel: " + (isUsed ? "yes" : "no") + "\n";
		auto const result = parseConfig(view(text));
		ASSERT_TRUE(result.isOk()) << result.getError();
		ASSERT_TRUE((*result).usesKernelTls.isSome());
		EXPECT_EQ(isUsed, *(*result).usesKernelTls);
	}

	EXPECT_EQ("line 4: 'tls-kernel': it has to be yes or no", problemOf(std::string{kLocal} + "tls-kernel: 1\n"));
	EXPECT_EQ("'tls-kernel': it has no effect without a tls endpoint",
			  problemOf(std::string{kLocal} + "tls-kernel: no\n"));
}


TEST(TestConfig, unknownSettingIsAnError) {
	EXPECT_EQ("line 4: 'tls-revokd': there is no such setting", problemOf(std::string{kLocal} + "tls-revokd: /crl\n"));
	EXPECT_EQ("line 4: 'Auth': there is no such setting", problemOf(std::string{kLocal} + "Auth: local\n"));
}


TEST(TestConfig, repeatedSettingIsAnError) {
	EXPECT_EQ("line 4: 'auth': it is given twice", problemOf(std::string{kLocal} + "auth: local\n"));
	EXPECT_EQ("line 6: 'max-clients': it is given twice",
			  problemOf(std::string{kLocal} + "max-clients: 1\n\nmax-clients: 1\n"));
}


TEST(TestConfig, textThatIsNoSettingIsAnError) {
	EXPECT_EQ("line 4: there is no name before the ':'", problemOf(std::string{kLocal} + ": local\n"));
	EXPECT_EQ("line 1: there is no name before the ':'", problemOf(std::string{"  :\n"} + kLocal));
	EXPECT_EQ("line 4: 'max-clients': it has no value", problemOf(std::string{kLocal} + "max-clients:\n"));
	EXPECT_EQ("line 4: 'max-clients': it has no value", problemOf(std::string{kLocal} + "max-clients: # 3\n"));
	EXPECT_EQ("it is not a text file", problemOf(std::string{kLocal} + std::string{"share: b /c\0d\n", 14}));

	EXPECT_EQ("line 4: it has to be <name>: <value>", problemOf(std::string{kLocal} + "max-clients 3\n"));
	EXPECT_EQ("line 6: it has to be <name>: <value>", problemOf(std::string{kLocal} + "# Comment\n\nmax-clients 3\n"));
}


TEST(TestConfig, commentNeverCutsWord) {
	EXPECT_EQ("line 4: 'share': a comment needs a space before the '#', and a value can not have one",
			  problemOf(std::string{kLocal} + "share: b /srv/a#b\n"));
	EXPECT_EQ("line 4: 'share': it has to be a name and an absolute path",
			  problemOf(std::string{kLocal} + "share: b #/srv/a\n"));
}


TEST(TestConfig, endpointsAreChecked) {
	auto const rest	  = without(kLocal, "listen");
	auto const syntax = "line 3: 'listen': it has to be tls:<address>:<port>, unix:<path> or systemd";
	EXPECT_EQ("line 3: 'listen': tcp has no encryption: use tls", problemOf(rest + "listen: tcp:[::]:564\n"));
	EXPECT_EQ("line 3: 'listen': the port is missing", problemOf(rest + "listen: tls:127.0.0.1\n"));
	EXPECT_EQ("line 3: 'listen': the path of a socket has to be absolute", problemOf(rest + "listen: unix:s\n"));
	EXPECT_EQ(syntax, problemOf(rest + "listen: udp:127.0.0.1:1\n"));
	EXPECT_EQ(syntax, problemOf(rest + "listen: 5640\n"));

	auto many = rest;
	for (uint32 i = 0; i < Config::MaxEndpoints; ++i) {
		many += "listen: unix:/s" + std::to_string(i) + "\n";
	}
	EXPECT_EQ("none", problemOf(many));
	EXPECT_EQ("line 11: 'listen': there are too many", problemOf(many + "listen: unix:/s\n"));
}


TEST(TestConfig, sharesAreChecked) {
	auto const rest	   = without(kLocal, "share");
	auto const badName = "line 3: 'share': it has to begin with a name, which can not have a '/'";
	auto const badPath = "line 3: 'share': it has to be a name and an absolute path";
	EXPECT_EQ(badName, problemOf(rest + "share: /srv\n"));
	EXPECT_EQ(badName, problemOf(rest + "share: a/b /srv\n"));
	EXPECT_EQ(badName, problemOf(rest + "share: . /srv\n"));
	EXPECT_EQ(badName, problemOf(rest + "share: .. /srv\n"));
	EXPECT_EQ(badPath, problemOf(rest + "share: a\n"));
	EXPECT_EQ(badPath, problemOf(rest + "share: a srv\n"));
	EXPECT_EQ("line 4: 'share': another one has the same name", problemOf(rest + "share: a /b\nshare: a /c\n"));
	EXPECT_EQ("none", problemOf(rest + "share: a /b\nshare:\tc\t/b\n"));

	auto many = rest;
	for (uint32 i = 0; i < Config::MaxShares; ++i) {
		many += "share: s" + std::to_string(i) + " /srv\n";
	}
	EXPECT_EQ("none", problemOf(many));
	EXPECT_EQ("line 67: 'share': there are too many", problemOf(many + "share: s /srv\n"));
}


TEST(TestConfig, mechanismsAreChecked) {
	auto const rest	   = without(kLocal, "auth");
	auto const problem = "line 3: 'auth': the mechanisms are: certificate, local, gateway";
	EXPECT_EQ(problem, problemOf(rest + "auth: none\n"));
	EXPECT_EQ(problem, problemOf(rest + "auth: nothing, local\n"));
	EXPECT_EQ(problem, problemOf(rest + "auth: local,\n"));
	EXPECT_EQ(problem, problemOf(rest + "auth: local certificate\n"));
}


TEST(TestConfig, usersOfAGatewayHaveALimit) {
	auto const gateway = without(without(without(kValid, "listen: unix"), "share"), "auth") +
						 "auth: certificate\n"
						 "forward: /run/apsiod/users\n";
	auto const limitOf = [](std::string const& text) {
		auto const config = parseConfig(view(text));
		return config ? int64{(*config).mostClientsPerUser()} : int64{-1};
	};
	EXPECT_EQ(0, limitOf(kLocal));
	EXPECT_EQ(8, limitOf(gateway));
	EXPECT_EQ(64, limitOf(gateway + "max-clients: 256\n"));
	EXPECT_EQ(1, limitOf(gateway + "max-clients: 3\n"));
	EXPECT_EQ(20, limitOf(gateway + "max-clients-per-user: 20\n"));
	EXPECT_EQ(32, limitOf(gateway + "max-clients-per-user: 32\n"));

	EXPECT_EQ("'max-clients-per-user': it has no effect if it is more than 'max-clients'",
			  problemOf(gateway + "max-clients-per-user: 33\n"));
	EXPECT_EQ("'max-clients-per-user': it has no effect without 'forward': there is one user",
			  problemOf(std::string{kLocal} + "max-clients-per-user: 2\n"));
	EXPECT_EQ("line 4: 'max-clients-per-user': it is not a number in the valid range",
			  problemOf(std::string{kLocal} + "max-clients-per-user: 0\n"));
}


TEST(TestConfig, pathsAreAbsolute) {
	EXPECT_EQ("line 8: 'tls-key': it has to be an absolute path",
			  problemOf(without(kValid, "tls-key") + "tls-key: server.key\n"));
}


TEST(TestConfig, numbersAreChecked) {
	auto const clients = "line 4: 'max-clients': it is not a number in the valid range";
	auto const memory  = "line 4: 'memory-mib': it is not a number in the valid range";
	for (auto const* value : {"0", "-1", "16777217", "4294967297", "many", "3 4", "1.5"}) {
		EXPECT_EQ(clients, problemOf(std::string{kLocal} + "max-clients: " + value + "\n")) << value;
	}
	for (auto const* value : {"0", "15", "1048577", "256M"}) {
		EXPECT_EQ(memory, problemOf(std::string{kLocal} + "memory-mib: " + value + "\n")) << value;
	}
	EXPECT_EQ("none", problemOf(std::string{kLocal} + "max-clients: 16777216\nmemory-mib: 1048576\n"));
	EXPECT_EQ("none", problemOf(std::string{kLocal} + "max-clients: 1\nmemory-mib: 16\n"));
	EXPECT_EQ("none", problemOf(std::string{kLocal} + "reserve-mib: 0\n"));
	EXPECT_EQ("line 4: 'reserve-mib': it is not a number in the valid range",
			  problemOf(std::string{kLocal} + "reserve-mib: -1\n"));

	for (auto const* key : {"file-threads", "send-threads"}) {
		for (auto const* value : {"-1", "257", "many"}) {
			EXPECT_EQ(std::string{"line 4: '"} + key + "': it is not a number in the valid range",
					  problemOf(std::string{kLocal} + key + ": " + value + "\n"))
				<< value;
		}
		for (auto const* value : {"0", "256"}) {
			EXPECT_EQ("none", problemOf(std::string{kLocal} + key + ": " + value + "\n")) << value;
		}
	}
}


TEST(TestConfig, logLevelIsChecked) {
	for (auto const* value : {"error", "warning", "info", "debug"}) {
		EXPECT_EQ("none", problemOf(std::string{kLocal} + "log-level: " + value + "\n")) << value;
	}
	for (auto const* value : {"Info", "all", "3"}) {
		EXPECT_EQ("line 4: 'log-level': it has to be error, warning, info or debug",
				  problemOf(std::string{kLocal} + "log-level: " + value + "\n"))
			<< value;
	}
}


TEST(TestConfig, telemetryGoesToThisComputerOnly) {
	auto const collectorOf = [](std::string const& value) {
		auto const text	  = std::string{kLocal} + "telemetry: " + value + "\n";
		auto const config = parseConfig(view(text));
		return config && (*config).telemetry ? (*(*config).telemetry).name() : std::string{"none"};
	};
	EXPECT_EQ("127.0.0.1:4318", collectorOf("http://127.0.0.1"));
	EXPECT_EQ("127.0.0.1:9", collectorOf("http://127.0.0.1:9"));
	EXPECT_EQ("127.1.20.255:65535", collectorOf("http://127.1.20.255:65535"));
	EXPECT_EQ("[::1]:4318", collectorOf("http://[::1]"));
	EXPECT_EQ("[::1]:80", collectorOf("http://[::1]:80"));

	for (auto const* value :
		 {"127.0.0.1:4318", "https://127.0.0.1", "http://", "http://localhost:4318", "http://10.0.0.1:4318",
		  "http://127.0.0", "http://127.0.0.", "http://127.0.0.256", "http://127.0.0.1.1", "http://127.0.0.1:",
		  "http://127.0.0.1:0", "http://127.0.0.1:65536", "http://127.0.0.1:4318/", "http://127.0.0.1/v1/metrics",
		  "http://127.0.0.1@10.0.0.1", "http://[::]", "http://[::1", "http://[::1]4318", "yes"}) {
		EXPECT_EQ("line 4: 'telemetry': it has to be http:// and an address of this computer, such as "
				  "http://127.0.0.1:4318",
				  problemOf(std::string{kLocal} + "telemetry: " + value + "\n"))
			<< value;
	}
}


TEST(TestConfig, telemetryIsOff) {
	auto const text	  = std::string{kLocal};
	auto const config = parseConfig(view(text));
	ASSERT_TRUE(config);
	EXPECT_FALSE((*config).telemetry);
}


TEST(TestConfig, telemetryInterval) {
	auto const intervalOf = [](std::string const& settings) {
		auto const text	  = kLocal + settings;
		auto const config = parseConfig(view(text));
		return config && (*config).telemetry ? int{(*(*config).telemetry).interval} : 0;
	};
	EXPECT_EQ(15, intervalOf("telemetry: http://127.0.0.1\n"));
	EXPECT_EQ(1, intervalOf("telemetry: http://127.0.0.1\ntelemetry-interval: 1\n"));
	EXPECT_EQ(3600, intervalOf("telemetry-interval: 3600\ntelemetry: http://127.0.0.1\n"));

	for (auto const* value : {"0", "3601", "15s"}) {
		EXPECT_EQ("line 4: 'telemetry-interval': it is not a number in the valid range",
				  problemOf(std::string{kLocal} + "telemetry-interval: " + value + "\n"))
			<< value;
	}
	EXPECT_EQ("'telemetry-interval': it has no effect without 'telemetry'",
			  problemOf(std::string{kLocal} + "telemetry-interval: 30\n"));
}


TEST(TestConfig, threadsWithoutEffectAreAnError) {
	auto const gateway = without(without(without(kValid, "listen: unix"), "share"), "auth") + "auth: certificate\n"
						 "forward: /run/apsiod/users\n";
	ASSERT_EQ("none", problemOf(gateway));
	for (auto const* key : {"file-threads", "send-threads"}) {
		EXPECT_EQ(std::string{"'"} + key + "': it has no effect with 'forward': set it for the daemons of the users",
				  problemOf(gateway + key + ": 2\n"));
	}

	// They encrypt, whether the kernel does it for them or not
	EXPECT_EQ("none", problemOf(std::string{kValid} + "tls-kernel: no\nsend-threads: 2\n"));
}
