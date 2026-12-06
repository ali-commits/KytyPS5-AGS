#include "graphics/presentation/window/presentationPolicy.h"

#include <cstdio>
#include <cstdlib>
#include <deque>

using namespace Libs::Graphics;

namespace {
void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "PresentationTests FAIL: %s\n", message);
		std::exit(1);
	}
}

struct Visibility { int session; };
struct Event { int session, kind, id; };
} // namespace

int main() {
	std::deque<Visibility> visibility {{1}, {2}};
	std::deque<Event> input {{1, 0, 0}, {2, 0, 1}};
	Visibility latest {};
	Check(ConsumeNewestOverlayVisibility(visibility, input, latest), "visibility update available");
	Check(latest.session == 2 && input.size() == 1 && input.front().id == 1,
	      "stale visibility update preserves only current modal input");
	Check(!ConsumeNewestOverlayVisibility(visibility, input, latest), "stale wake has no update");
	Check(CanCoalesceOverlayInput(input.front(), Event {2, 0, 1}), "same-axis events coalesce");
	Check(!CanCoalesceOverlayInput(input.front(), Event {2, 0, 2}), "distinct axes do not coalesce");

	ModalControllerInput controller;
	controller.SetButton(7, true);
	controller.SetAxis(0, -0.8f);
	Check(controller.ButtonDown(7) && controller.Axis(0) == -0.8f, "modal holds gamepad input");
	controller = {};
	Check(!controller.ButtonDown(7) && controller.Axis(0) == 0.0f, "reset clears modal input");
}
