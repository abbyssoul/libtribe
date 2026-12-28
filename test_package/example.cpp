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
	auto maybeAddr = tribe::tryParseAddress("127.0.0.1:5670");
	if (!maybeAddr) {
		return EXIT_FAILURE;
	}

	auto maybeModel = tribe::makeTribeModel(tribe::NodeInfo{{1}, 0});
	if (!maybeModel) {
		return EXIT_FAILURE;
	}

	auto model = maybeModel.moveResult();
	auto const effects = tribe::handleMessage(model, tribe::ConnectRequest{{{2}, 1}}, *maybeAddr);
	if (!effects) {
		return EXIT_FAILURE;
	}

	return (model.members().size() == 1U && (*effects).messages.size() == 1U)
			? EXIT_SUCCESS
			: EXIT_FAILURE;
}
