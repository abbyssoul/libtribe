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
#include <tribe/tribe.hpp>

#include <cstdlib>


int main() {
	auto maybeSelf = tribe::tryParseAddress("127.0.0.1:5670");
	auto maybePeer = tribe::tryParseAddress("127.0.0.1:5671");
	if (!maybeSelf || !maybePeer) {
		return EXIT_FAILURE;
	}

	auto maybeEngine = tribe::makeTribeEngine(tribe::NodeInfo{.id = {1}, .gen = 1}, *maybeSelf);
	if (!maybeEngine) {
		return EXIT_FAILURE;
	}

	auto engine = maybeEngine.moveResult();
	auto const step = engine.onMessage(100, *maybePeer, tribe::ConnectRequest{.nodeInfo = {.id = {2}, .gen = 1}});
	if (!step) {
		return EXIT_FAILURE;
	}

	return (engine.model().members().size() == 1U && (*step).directives.size() == 1U)
			? EXIT_SUCCESS
			: EXIT_FAILURE;
}
