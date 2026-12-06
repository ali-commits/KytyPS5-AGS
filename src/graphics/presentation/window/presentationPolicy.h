#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>

namespace Libs::Graphics {


// Called with both visibility and input locks held; extra SDL wakeups may be stale.
template <typename Visibility, typename Input>
bool ConsumeNewestOverlayVisibility(std::deque<Visibility>& visibility, std::deque<Input>& input,
                                    Visibility& update) {
	if (visibility.empty()) return false;
	update = visibility.back();
	visibility.clear();
	std::erase_if(input, [&](const auto& event) { return event.session != update.session; });
	return true;
}

template <typename Input>
bool CanCoalesceOverlayInput(const Input& previous, const Input& next) {
	return previous.session == next.session && previous.kind == next.kind &&
	       previous.id == next.id;
}

class ModalControllerInput {
public:
	void SetButton(int button, bool down) noexcept {
		if (button < 0 || button >= 32) return;
		const uint32_t bit = uint32_t {1} << button;
		m_buttons = down ? m_buttons | bit : m_buttons & ~bit;
	}
	void SetAxis(int axis, float value) noexcept {
		if (axis >= 0 && axis < 4) m_axes[axis] = value;
	}
	bool ButtonDown(int button) const noexcept {
		return button >= 0 && button < 32 && (m_buttons & (uint32_t {1} << button)) != 0;
	}
	float Axis(int axis) const noexcept {
		return axis >= 0 && axis < 4 ? m_axes[axis] : 0.0f;
	}

private:
	uint32_t m_buttons = 0;
	std::array<float, 4> m_axes {};
};

} // namespace Libs::Graphics
