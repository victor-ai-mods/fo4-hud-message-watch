#pragma once

namespace HMW
{
	// Subscribes to every HUD message the engine sends and starts the once-a-second queue snapshots.
	void Start();

	// A line in the session log (save loads, new game).
	void Note(std::string_view a_text);
}
