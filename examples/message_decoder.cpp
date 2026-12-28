/*
*  Copyright 2018 Ivan Ryabov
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
 * libtribe Example: Message Decoder
 *	@file		examples/message_decoder.cpp
 *	@brief		Decode a binary tribe gossip datagram from a file or stdin
 ******************************************************************************/
#include "tribe/ostream.hpp"
#include "tribe/protocol/messageParser.hpp"

#include <clime/parser.hpp>
#include <solace/memoryManager.hpp>
#include <solace/output_utils.hpp>
#include <solace/stringView.hpp>
#include <solace/version.hpp>

#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>


using namespace Solace;
using namespace tribe;


namespace /* anonymous */ {

Version const AppVersion{0, 1, 0};

struct DecoderConfig {
	Gossip::size_type maxMessageSize{Gossip::MaxMessageSize};
	StringView        filePath{};
};

struct GossipMessagePrinter {
	void operator() (ConnectRequest const& msg) const {
		std::cout << "ConnectRequest { \"nodeInfo\": " << msg.nodeInfo
				  << ", \"token\": " << msg.token
				  << ", \"auth\": " << msg.auth << " }\n";
	}

	void operator() (ConnectResponseAck const& msg) const {
		std::cout << "ConnectResponseAck { \"self\": " << msg.self
				  << ", \"token\": " << msg.token << " }\n";
	}

	void operator() (ConnectResponseRedirect const& msg) const {
		std::cout << "ConnectResponseRedirect { \"altAddress\": " << msg.altAddress
				  << ", \"reason\": " << msg.reason << " }\n";
	}

	void operator() (ConnectResponseRejected const& msg) const {
		std::cout << "ConnectResponseRejected { \"reason\": " << msg.reason << " }\n";
	}

	void operator() (LeaveMessage const& msg) const {
		std::cout << "LeaveMessage { \"nodeInfo\": " << msg.nodeInfo
				  << ", \"token\": " << msg.token << " }\n";
	}

	void operator() (PingMessage const& msg) const {
		std::cout << "PingMessage { \"originId\": " << msg.originId
				  << ", \"targetId\": " << msg.targetId
				  << ", \"ttl\": " << static_cast<uint32>(msg.ttl) << " }\n";
	}

	void operator() (PongMessage const& msg) const {
		std::cout << "PongMessage { \"originId\": " << msg.originId
				  << ", \"targetInfo\": " << msg.targetInfo
				  << ", \"ttl\": " << static_cast<uint32>(msg.ttl) << " }\n";
	}

	void operator() (BroadcastMessage const& msg) const {
		std::cout << "BroadcastMessage { \"nodeInfo\": " << msg.nodeInfo << " }\n";
	}
};


bool
readAndPrintMessage(std::istream& input, MemoryResource& memBuffer, MessageParser const& parser) {
	auto const capacity = memBuffer.size();
	auto*      rawDest  = reinterpret_cast<char*>(memBuffer.view().dataAddress());

	input.read(rawDest, static_cast<std::streamsize>(capacity));
	auto const bytesRead = input.gcount();
	if (bytesRead <= 0) {
		std::cerr << "Error: No message bytes read from input\n";

		return false;
	}

	ByteReader reader{memBuffer.view().slice(0, static_cast<MemoryView::size_type>(bytesRead))};
	auto const maybeMessage = parser.parse(reader);
	if (!maybeMessage) {
		std::cerr << "Error: Failed to parse message: " << maybeMessage.getError() << '\n';

		return false;
	}

	std::visit(GossipMessagePrinter{}, *maybeMessage);

	return true;
}

}  // anonymous namespace


int
main(int argc, char const* argv[]) {
	using clime::Parser;

	DecoderConfig config{};

	auto const action = Parser{"Parse a binary tribe gossip message from a file or stdin"}
								.options({
										Parser::printHelp(),
										Parser::printVersion("message_decoder", AppVersion),
										{{"m", "max-size"}, "Maximum message buffer size in bytes",
										 &config.maxMessageSize},
										{{"f", "file"}, "Input file path (reads stdin if omitted)", &config.filePath},
								})
								.parseDetailed(argc, argv);

	if (!action) {
		auto const& error = action.getError();
		if (!error.cause) {
			return EXIT_SUCCESS;
		}
		std::cerr << "Invalid argument at index " << error.index << ": " << error.cause << '\n';

		return EXIT_FAILURE;
	}

	if (config.maxMessageSize == 0) {
		std::cerr << "Option --max-size requires a positive integer value.\n";

		return EXIT_FAILURE;
	}

	auto& memManager = getSystemHeapMemoryManager();
	auto  buffer     = memManager.allocate(config.maxMessageSize);
	if (!buffer) {
		std::cerr << "Failed to allocate message buffer: " << buffer.getError() << '\n';

		return EXIT_FAILURE;
	}

	MessageParser const parser{};
	if (!config.filePath.empty()) {
		std::string const pathStr{config.filePath.data(), config.filePath.size()};
		std::ifstream     input{pathStr, std::ios::binary};
		if (!input) {
			std::cerr << "Failed to open file: " << std::quoted(pathStr) << '\n';

			return EXIT_FAILURE;
		}

		return readAndPrintMessage(input, *buffer, parser) ? EXIT_SUCCESS : EXIT_FAILURE;
	}

	return readAndPrintMessage(std::cin, *buffer, parser) ? EXIT_SUCCESS : EXIT_FAILURE;
}
