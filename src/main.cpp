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
#include "daemon.hpp"

#include <clime/parser.hpp>
#include <kvic/kvic.hpp>

#include <solace/output_utils.hpp>

#include <cerrno>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <system_error>

#include <fcntl.h>
#include <sysexits.h>
#include <unistd.h>

using namespace Solace;


namespace {

/// Text of the configuration file. It lives as long as the process, as the settings refer to it.
char gConfigText[StringView::MaxSize];


/// Read a whole file. @return Its text, or none after an error, which is reported.
Optional<StringView>
readFile(StringView configFile) {
	auto const path = std::string{configFile.data(), configFile.size()};
	auto const fd	 = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
	auto	   error = fd < 0 ? errno : 0;
	size_t	   size	 = 0;
	while (error == 0) {
		char	   probe;
		auto const isFull = size == sizeof(gConfigText);
		auto const count  = isFull ? ::read(fd, &probe, 1) : ::read(fd, gConfigText + size, sizeof(gConfigText) - size);
		if (count == 0) {
			break;
		}
		if (count < 0) {
			error = errno == EINTR ? 0 : errno;
		} else if (isFull) {
			error = EFBIG;
		} else {
			size += static_cast<size_t>(count);
		}
	}
	if (fd >= 0) {
		::close(fd);
	}

	if (error != 0) {
		std::cerr << "Can not read '" << path << "': " << std::generic_category().message(error) << '\n';
		return none;
	}
	return StringView{gConfigText, size};
}


/// @return Exit code of the process. The service is not started again after EX_CONFIG, as that would not help.
int
serve(StringView path, bool checksOnly) {
	auto const text = readFile(path);
	if (!text) {
		return EX_CONFIG;
	}

	auto const config = apsiod::parseConfig(*text);
	if (!config) {
		std::cerr << path << ": " << config.getError() << '\n';
		return EX_CONFIG;
	}

	auto const mode	  = checksOnly ? apsiod::Daemon::Mode::Check : apsiod::Daemon::Mode::Serve;
	auto const daemon = apsiod::Daemon::make(*config, mode);
	if (!daemon) {  // It has said why
		return EXIT_FAILURE;
	}

	if (checksOnly) {
		std::cout << path << ": no problems found\n";
	} else {
		(*daemon)->run();
	}

	return EXIT_SUCCESS;
}

}  // anonymous namespace


int
main(int argc, char const* argv[]) {
	using clime::Parser;

	auto const version	  = Version{APSIOD_VERSION_MAJOR, APSIOD_VERSION_MINOR, APSIOD_VERSION_PATCH};
	auto	   configFile = StringView{"/etc/apsiod/apsiod.conf"};
	auto	   checksOnly = false;

	auto const action =
		Parser{"Serve files over 9P, encrypted by TLS"}
			.options({Parser::printHelp(),
					  Parser::printVersion("apsiod", version),
					  {{"c", "config"}, "Configuration file, by default /etc/apsiod/apsiod.conf", &configFile},
					  {{"t", "check"}, "Find mistakes in the configuration, but serve nothing", &checksOnly}})
			.parseDetailed(argc, argv);
	if (!action) {
		auto const& error = action.getError();
		if (!error.cause) {	 // --help or --version
			return EXIT_SUCCESS;
		}
		std::cerr << "apsiod: invalid argument '" << (error.index < static_cast<uint32>(argc) ? argv[error.index] : "")
				  << "'. Try --help\n";
		return EXIT_FAILURE;
	}

	try {
		return serve(configFile, checksOnly);
	} catch (std::exception const& e) {
		std::cerr << "apsiod: " << e.what() << '\n';
		return EXIT_FAILURE;
	}
}
