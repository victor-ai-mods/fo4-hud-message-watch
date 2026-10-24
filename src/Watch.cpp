#include "Watch.h"

namespace HMW
{
	namespace
	{
		using GFxValue = RE::Scaleform::GFx::Value;
		using ValueType = GFxValue::ValueType;

		// Engine side, Fallout 4 1.10.163: names from Fallout4.pdb, offsets read in the disassembly (2026-10-24).
		//
		// Path of a message: SendHUDMessage::ShowHUDMessage -> ShowHUDMessageEvent -> HUDMessagesModel queue ->
		// (only while CanDisplayNextHUDMessage is true) HUDMessageDisplayDataEvent -> one slot in the HUDMessages
		// component -> AS3 Messages_mc.MessageArray -> Messages_mc.Update() shows it (vanilla HUDMenu.swf, class
		// Messages). HUDMessagesModel::UpdateHUDModel and HUDMessages::UpdateDisplayObject both skip their work
		// while a quest Vault Boy (HUDQuestVaultBoySwfName has a value) or a featured-item Vault Boy is showing, or
		// while the console is open. A save load recreates HUDDataModel (GameUIModel), with the messages model in it.
		struct ShowHUDMessageEvent
		{
			RE::BSFixedString text;          // 00
			RE::BSFixedString sound;         // 08
			bool              throttle;      // 10 HUDMessagesModel::IsThrottled is asked
			bool              warning;       // 11 HUDMessageItemData.isWarning
			bool              radioStation;  // 12 HUDMessageItemData.isRadioStation
		};
		static_assert(sizeof(ShowHUDMessageEvent) == 0x18);

		// BSTGlobalEvent::EventSource<ShowHUDMessageEvent>* (made on first use); its BSTEventSource at +0x10.
		constexpr std::uint64_t kShowMessageSourceID = 150161;
		// HUDDataModel* (BSTSingletonSDM), HUDMessagesModel at +0xA08.
		constexpr std::uint64_t kHUDDataModelID = 910584;
		constexpr std::size_t   kMessagesModel = 0xA08;
		// Value of the Setting bShowHUDMessages:Interface: false = HUDMessagesModel drops every message.
		constexpr std::uint64_t kShowHUDMessagesID = 910626;
		// HUDMessages vftable: the HUDComponentBase of Messages_mc among HUDMenu::hudObjects.
		constexpr std::uint64_t kHUDMessagesVtblID = 724321;

		constexpr std::size_t   kKeepSnapshots = 180;  // 3 minutes before a stuck queue
		constexpr std::size_t   kKeepEvents = 200;
		constexpr std::size_t   kKeepSessions = 30;
		constexpr std::uint32_t kStuckQueued = 15;   // s: a message waits and nothing changes
		constexpr std::uint32_t kStuckShown = 40;    // s: the shown messages stay the same (they fade in ~5 s)
		constexpr std::uint32_t kStuckBlocked = 3;   // s: CanAddMessage false with nothing shown (never normal)
		constexpr std::uint32_t kFollowUp = 20;      // s of full snapshots after the dump
		constexpr auto          kDumpPause = 5min;   // at most one stuck file per 5 minutes

		std::string Stamp(bool a_forFile)
		{
			const auto  now = std::chrono::system_clock::now();
			const auto  time = std::chrono::system_clock::to_time_t(now);
			std::tm     tm{};
			localtime_s(&tm, &time);
			if (a_forFile) {
				return std::format("{:04}-{:02}-{:02}_{:02}-{:02}-{:02}"sv, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
					tm.tm_hour, tm.tm_min, tm.tm_sec);
			}
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
			return std::format("{:02}:{:02}:{:02}.{:03}"sv, tm.tm_hour, tm.tm_min, tm.tm_sec, ms);
		}

		std::string Text(const RE::BSFixedString& a_string)
		{
			const auto text = a_string.c_str();
			return text ? text : "";
		}

		template <class T>
		T At(const std::byte* a_base, std::size_t a_offset)
		{
			return *reinterpret_cast<const T*>(a_base + a_offset);
		}

		std::string StringAt(const std::byte* a_base, std::size_t a_offset)
		{
			return Text(*reinterpret_cast<const RE::BSFixedString*>(a_base + a_offset));
		}

		RE::BSSpinLock& LockAt(const std::byte* a_base, std::size_t a_offset)
		{
			return *reinterpret_cast<RE::BSSpinLock*>(const_cast<std::byte*>(a_base) + a_offset);
		}

		// An engine spin lock taken with a bound: a lock that stays busy (an object a load is rebuilding) skips the
		// read instead of hanging the UI thread.
		class TryLock
		{
		public:
			explicit TryLock(RE::BSSpinLock& a_lock) :
				_lock(a_lock)
			{
				for (int i = 0; i < 1000 && !_locked; ++i) {
					_locked = _lock.try_lock();
					if (!_locked) {
						std::this_thread::yield();
					}
				}
			}
			~TryLock()
			{
				if (_locked) {
					_lock.unlock();
				}
			}
			TryLock(const TryLock&) = delete;
			TryLock& operator=(const TryLock&) = delete;

			explicit operator bool() const { return _locked; }

		private:
			RE::BSSpinLock& _lock;
			bool            _locked{ false };
		};

		// BSTValueEventSink/Source value: "-" = no value.
		std::string Optional(const std::byte* a_base, std::size_t a_value, std::size_t a_has)
		{
			return At<bool>(a_base, a_has) ? (At<bool>(a_base, a_value) ? "1" : "0") : "-";
		}

		struct Snapshot
		{
			std::string time;
			std::string line;    // compact state; the session log gets it whenever it changes
			std::string detail;  // every child of Messages_mc, the Vault Boy clips
		};

		struct State
		{
			std::mutex                            lock;
			std::filesystem::path                 dir;
			std::ofstream                         session;
			std::ofstream                         stuck;
			std::deque<Snapshot>                  snapshots;
			std::deque<std::string>               events;
			std::string                           lastLine;
			std::string                           lastKey;
			std::uint32_t                         unchanged{ 0 };
			std::uint32_t                         blocked{ 0 };
			std::uint32_t                         followUp{ 0 };
			bool                                  dumped{ false };
			std::chrono::steady_clock::time_point lastDump{};
			const std::byte*                      dataModel{ nullptr };
			bool                                  registered{ false };
			std::atomic_bool                      pending{ false };
		};

		State& G()
		{
			static State state;
			return state;
		}

		void Write(std::ofstream& a_file, const std::string& a_text)
		{
			if (a_file.is_open()) {
				a_file << a_text << '\n';
				a_file.flush();
			}
		}

		void Event(std::string a_line)
		{
			auto&                  g = G();
			const std::scoped_lock locker(g.lock);
			Write(g.session, a_line);
			Write(g.stuck, a_line);
			g.events.push_back(std::move(a_line));
			while (g.events.size() > kKeepEvents) {
				g.events.pop_front();
			}
		}

		class MessageSink final : public RE::BSTEventSink<ShowHUDMessageEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const ShowHUDMessageEvent& a_event, RE::BSTEventSource<ShowHUDMessageEvent>*) override
			{
				Event(std::format("[{}] MSG '{}' sound '{}' throttle {} warning {} radio {}"sv, Stamp(false), Text(a_event.text),
					Text(a_event.sound), a_event.throttle, a_event.warning, a_event.radioStation));
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		MessageSink g_sink;

		bool Register()
		{
			REL::Relocation<std::byte**> holder{ REL::ID(kShowMessageSourceID) };
			const auto                   source = *holder.get();
			if (!source) {
				return false;
			}
			reinterpret_cast<RE::BSTEventSource<ShowHUDMessageEvent>*>(source + 0x10)->RegisterSink(&g_sink);
			logger::info("ShowHUDMessageEvent sink registered"sv);
			return true;
		}

		// ---- AS3 side (HUDMenu movie) ----

		std::string Describe(const GFxValue& a_value)
		{
			switch (a_value.GetType()) {
			case ValueType::kUndefined:
				return "undef";
			case ValueType::kNull:
				return "null";
			case ValueType::kBoolean:
				return a_value.GetBoolean() ? "true" : "false";
			case ValueType::kInt:
				return std::to_string(a_value.GetInt());
			case ValueType::kUInt:
				return std::to_string(a_value.GetUInt());
			case ValueType::kNumber:
				return std::format("{:.2f}"sv, a_value.GetNumber());
			case ValueType::kString:
				return std::format("'{}'"sv, a_value.GetString());
			default:
				return a_value.IsObject() ? "object" : "?";
			}
		}

		std::string Member(const GFxValue& a_object, const char* a_name)
		{
			GFxValue value;
			if (!a_object.IsObject() || !a_object.GetMember(a_name, &value)) {
				return "-";
			}
			return Describe(value);
		}

		double Number(const GFxValue& a_object, const char* a_name)
		{
			GFxValue value;
			if (!a_object.IsObject() || !a_object.GetMember(a_name, &value)) {
				return 0.0;
			}
			switch (value.GetType()) {
			case ValueType::kInt:
				return value.GetInt();
			case ValueType::kUInt:
				return value.GetUInt();
			case ValueType::kNumber:
				return value.GetNumber();
			default:
				return 0.0;
			}
		}

		// AS3 uint(x): ToUint32.
		std::uint32_t ToUint(double a_value)
		{
			return static_cast<std::uint32_t>(static_cast<std::int64_t>(a_value));
		}

		std::string Clip(RE::Scaleform::GFx::ASMovieRootBase* a_root, const char* a_path, const char* a_label)
		{
			GFxValue clip;
			if (!a_root->GetVariable(&clip, a_path) || !clip.IsObject()) {
				return std::format("  {}: none\n"sv, a_label);
			}
			return std::format("  {}: visible {} alpha {} x {} y {} height {} frame {} children {}\n"sv, a_label, Member(clip, "visible"),
				Member(clip, "alpha"), Member(clip, "x"), Member(clip, "y"), Member(clip, "height"), Member(clip, "currentFrame"),
				Member(clip, "numChildren"));
		}

		struct AsState
		{
			std::string line;
			std::string key;
			std::string detail;
			bool        queued{ false };
			bool        shown{ false };
			bool        blocked{ false };  // CanAddMessage false, nothing shown, nothing waiting in AS
		};

		AsState ReadMovie(RE::IMenu* a_hud)
		{
			AsState state;
			if (!a_hud || !a_hud->uiMovie || !a_hud->uiMovie->asMovieRoot) {
				state.line = "as: no movie";
				return state;
			}
			const auto root = a_hud->uiMovie->asMovieRoot.get();
			GFxValue   messages;
			if (!root->GetVariable(&messages, "root.HUDNotificationsGroup_mc.Messages_mc") || !messages.IsObject()) {
				state.line = "as: no Messages_mc";
				return state;
			}
			GFxValue array;
			messages.GetMember("MessageArray", &array);
			const auto queued = Member(array, "length");
			state.queued = queued != "0" && queued != "-";

			std::string                 shownTexts;
			std::vector<GFxValue>       items;
			const auto                  children = static_cast<std::int32_t>(Number(messages, "numChildren"));
			for (std::int32_t i = 0; i < children && i < 16; ++i) {
				GFxValue                    child;
				const std::array<GFxValue, 1> args{ GFxValue(i) };
				if (!messages.Invoke("getChildAt", &child, args) || !child.IsObject()) {
					continue;
				}
				GFxValue data;
				child.GetMember("data", &data);
				const auto text = Member(data, "messageText");
				state.detail += std::format("  child {}: name {} y {} height {} visible {} alpha {} frame {} fadeIn {} fullyIn {} fadeOut {}"
											" fullyOut {} dirty {} text {}\n"sv,
					i, Member(child, "name"), Member(child, "y"), Member(child, "height"), Member(child, "visible"), Member(child, "alpha"),
					Member(child, "currentFrame"), Member(child, "fadeInStarted"), Member(child, "fullyFadedIn"),
					Member(child, "fadeOutStarted"), Member(child, "fullyFadedOut"), Member(child, "bIsDirty"), text);
				if (data.IsObject()) {
					items.push_back(child);
					shownTexts += (shownTexts.empty() ? "" : ", ") + text;
				}
			}
			// Messages.UpdatePositions with 2+ shown: uint(last.height) + 4 - uint(prev.y). A "previous" message lower
			// than that wraps the uint -> bAnimating forever, older messages slide down 1 px a frame, CanAddMessage false.
			std::string shift = "-";
			if (items.size() >= 2) {
				const auto last = ToUint(Number(items[items.size() - 1], "height"));
				const auto prev = ToUint(Number(items[items.size() - 2], "y"));
				shift = std::format("{}{}"sv, last + 4u - prev, prev > last + 4u ? " WRAP" : "");
			}
			state.shown = !items.empty();
			state.blocked = Member(messages, "CanAddMessage") == "false" && items.empty() && !state.queued;
			state.line = std::format("as arr {} shown {} add {} anim {} fadingOut {} shift {} [{}]"sv, queued, Member(messages, "ShownCount"),
				Member(messages, "CanAddMessage"), Member(messages, "bAnimating"), Member(messages, "fadingOutMessage"), shift, shownTexts);
			state.key = std::format("{}|{}"sv, queued, shownTexts);
			state.detail = std::format("  Messages_mc: visible {} alpha {} x {} y {} height {} maxClipHeight {} queued-flag {}\n"sv,
							   Member(messages, "visible"), Member(messages, "alpha"), Member(messages, "x"), Member(messages, "y"),
							   Member(messages, "height"), Member(messages, "maxClipHeight"), Member(messages, "bqueuedMessage")) +
			               state.detail +
			               Clip(root, "root.HUDNotificationsGroup_mc", "HUDNotificationsGroup_mc") +
			               Clip(root, "root.HUDNotificationsGroup_mc.QuestVaultBoy_mc", "QuestVaultBoy_mc") +
			               Clip(root, "root.HUDNotificationsGroup_mc.QuestUpdates_mc", "QuestUpdates_mc") +
			               Clip(root, "root.HUDNotificationsGroup_mc.ObjectiveUpdates_mc", "ObjectiveUpdates_mc") +
			               Clip(root, "root.BottomCenterGroup_mc.PerkVaultBoy_mc", "PerkVaultBoy_mc");
			return state;
		}

		// ---- C++ side ----

		struct ModelState
		{
			std::string line;
			std::string key;
			bool        queued{ false };
		};

		ModelState ReadModel(const std::byte* a_dataModel)
		{
			ModelState state;
			if (!a_dataModel) {
				state.line = "model: none";
				return state;
			}
			const auto  model = a_dataModel + kMessagesModel;
			std::string vaultBoy = "-";
			if (const TryLock locker(LockAt(model, 0x88)); !locker) {
				vaultBoy = "busy";
			} else if (At<bool>(model, 0x78)) {
				vaultBoy = std::format("'{}'"sv, StringAt(model, 0x70));
			}
			std::uint32_t count = 0;
			std::string   texts;
			std::string   head;
			if (const TryLock locker(LockAt(model, 0x138)); !locker) {
				texts = "busy";
			} else {
				count = At<std::uint32_t>(model, 0x130);
				// BSTObjectArena<ShowHUDMessageEvent>: head page +0x100, head item +0x128; 8 items of 0x18 a page,
				// the next page pointer right after them (page + 0xC0).
				auto page = At<const std::byte*>(model, 0x100);
				auto item = At<const std::byte*>(model, 0x128);
				for (std::uint32_t i = 0; i < count && i < 12 && page && item; ++i) {
					if (i == 0) {
						head = StringAt(item, 0);
					}
					texts += std::format("{}'{}'"sv, texts.empty() ? "" : ", ", StringAt(item, 0));
					item += 0x18;
					if (item >= page + 0xC0) {
						page = At<const std::byte*>(page, 0xC0);
						item = page;
					}
				}
			}
			state.queued = count > 0;
			state.line = std::format("model queue {} next {} vaultBoy {} featured {} hasMessages {} modes {} throttled {} [{}]"sv, count,
				Optional(model, 0x58, 0x59), vaultBoy, Optional(model, 0xB0, 0xB1), Optional(model, 0x98, 0x99), At<bool>(model, 0x15C),
				At<std::uint32_t>(model, 0xF0), texts);
			state.key = head;  // the queue moves when its head changes; new messages at the tail are no progress
			return state;
		}

		RE::HUDComponentBase* FindMessagesComponent(RE::HUDMenu* a_hud)
		{
			const auto vtbl = REL::ID(kHUDMessagesVtblID).address();
			for (const auto& object : a_hud->hudObjects) {
				const auto component = object.get();
				if (component && *reinterpret_cast<const std::uintptr_t*>(component) == vtbl) {
					return component;
				}
			}
			return nullptr;
		}

		std::string ReadComponent(RE::HUDMenu* a_hud, bool& a_queued)
		{
			const auto component = a_hud ? reinterpret_cast<const std::byte*>(FindMessagesComponent(a_hud)) : nullptr;
			if (!component) {
				return "comp: none";
			}
			std::string vaultBoy = "-";
			if (const TryLock locker(LockAt(component, 0x188)); !locker) {
				vaultBoy = "busy";
			} else if (At<bool>(component, 0x178)) {
				vaultBoy = std::format("'{}'"sv, StringAt(component, 0x170));
			}
			std::string slot = "-";
			if (const TryLock locker(LockAt(component, 0x1C0)); !locker) {
				slot = "busy";
			} else if (At<bool>(component, 0x1B0)) {
				slot = std::format("'{}' new {}"sv, StringAt(component, 0x198), At<bool>(component, 0x1B8));
				a_queued = a_queued || At<bool>(component, 0x1B8);
			}
			return std::format("comp next {} hasMessages {} vaultBoy {} featured {} slot {}"sv, Optional(component, 0x158, 0x159),
				Optional(component, 0x140, 0x141), vaultBoy, Optional(component, 0x1D0, 0x1D1), slot);
		}

		bool PausesHud(std::string_view a_menu)
		{
			static constexpr std::array overlays{ "HUDMenu"sv, "CursorMenu"sv, "FaderMenu"sv, "DialogueMenu"sv, "PowerArmorHUDMenu"sv,
				"ScopeMenu"sv };
			return std::ranges::find(overlays, a_menu) == overlays.end() && a_menu.find("HUD"sv) == std::string_view::npos;
		}

		void OpenStuckFile(State& a_g, const std::string& a_reason)
		{
			const auto path = a_g.dir / std::format("stuck_{}.log"sv, Stamp(true));
			a_g.stuck.open(path, std::ios::out | std::ios::trunc);
			Write(a_g.stuck, std::format("STUCK: {}\n\n== last {} snapshots =="sv, a_reason, a_g.snapshots.size()));
			for (const auto& snapshot : a_g.snapshots) {
				Write(a_g.stuck, std::format("[{}] {}\n{}"sv, snapshot.time, snapshot.line, snapshot.detail));
			}
			Write(a_g.stuck, std::format("== last {} messages sent =="sv, a_g.events.size()));
			for (const auto& event : a_g.events) {
				Write(a_g.stuck, event);
			}
			Write(a_g.stuck, "== after the trigger =="s);
			Write(a_g.session, std::format("[{}] STUCK ({}) -> {}"sv, Stamp(false), a_reason, path.filename().string()));
			logger::info("stuck queue ({}): {}"sv, a_reason, path.string());
		}

		void TakeSnapshot()
		{
			auto& g = G();
			g.pending = false;
			if (!g.registered) {
				g.registered = Register();
			}

			const auto ui = RE::UI::GetSingleton();
			if (!ui) {
				return;
			}
			std::string menus;
			bool        paused = false;
			bool        loading = false;
			for (const auto& menu : ui->menuStack) {
				if (menu) {
					const auto name = Text(menu->menuName);
					menus += (menus.empty() ? "" : ",") + name;
					paused = paused || PausesHud(name);
					loading = loading || name == "LoadingMenu"sv;
				}
			}
			if (loading) {
				return;  // a load may be rebuilding HUDDataModel right now
			}
			const auto hudMenu = ui->GetMenu("HUDMenu"sv);
			const auto hud = static_cast<RE::HUDMenu*>(hudMenu.get());

			REL::Relocation<const std::byte**> holder{ REL::ID(kHUDDataModelID) };
			const auto                         dataModel = *holder.get();
			REL::Relocation<const bool*>       showMessages{ REL::ID(kShowHUDMessagesID) };

			const auto model = ReadModel(dataModel);
			bool       queued = model.queued;
			const auto component = ReadComponent(hud, queued);
			const auto movie = ReadMovie(hud);
			queued = queued || movie.queued;

			Snapshot snapshot{ Stamp(false),
				std::format("{} | {} | {} | menus {} | ini {}"sv, model.line, component, movie.line, menus, *showMessages.get()), movie.detail };
			const auto key = model.key + "#" + movie.key;

			const std::scoped_lock locker(g.lock);
			if (dataModel != g.dataModel) {
				Write(g.session, std::format("[{}] HUDDataModel {:p}"sv, snapshot.time, static_cast<const void*>(dataModel)));
				g.dataModel = dataModel;
			}
			if (snapshot.line != g.lastLine) {
				Write(g.session, std::format("[{}] {}"sv, snapshot.time, snapshot.line));
				g.lastLine = snapshot.line;
			}
			if (g.followUp > 0) {
				Write(g.stuck, std::format("[{}] {}\n{}"sv, snapshot.time, snapshot.line, snapshot.detail));
				if (--g.followUp == 0) {
					g.stuck.close();
				}
			}

			if (key != g.lastKey || !(queued || movie.shown)) {
				g.lastKey = key;
				g.unchanged = 0;
				g.dumped = false;
			} else if (!paused) {
				++g.unchanged;
			}
			g.blocked = movie.blocked ? g.blocked + 1 : 0;
			const bool stuck = (queued && g.unchanged >= kStuckQueued) || (movie.shown && g.unchanged >= kStuckShown) ||
			                   g.blocked >= kStuckBlocked;
			const auto now = std::chrono::steady_clock::now();
			if (stuck && !g.dumped && g.followUp == 0 && (g.lastDump == std::chrono::steady_clock::time_point{} || now - g.lastDump >= kDumpPause)) {
				g.dumped = true;
				g.lastDump = now;
				g.followUp = kFollowUp;
				OpenStuckFile(g, g.blocked >= kStuckBlocked ?
				                     std::format("{} s CanAddMessage false with nothing shown"sv, g.blocked) :
				                     std::format("{} s without change, {}"sv, g.unchanged, queued ? "a message is waiting" : "the same messages stay shown"));
			}

			g.snapshots.push_back(std::move(snapshot));
			while (g.snapshots.size() > kKeepSnapshots) {
				g.snapshots.pop_front();
			}
		}

		void Poll()
		{
			const auto tasks = F4SE::GetTaskInterface();
			for (;;) {
				std::this_thread::sleep_for(1s);
				auto& g = G();
				if (tasks && !g.pending.exchange(true)) {
					tasks->AddUITask([]() { TakeSnapshot(); });
				}
			}
		}

		void OpenSession()
		{
			auto&      g = G();
			const auto logs = logger::log_directory();
			if (!logs) {
				logger::info("no log directory: no session file"sv);
				return;
			}
			g.dir = *logs / "HudMessageWatch";
			std::error_code error;
			std::filesystem::create_directories(g.dir, error);

			std::vector<std::filesystem::path> sessions;
			for (const auto& entry : std::filesystem::directory_iterator(g.dir, error)) {
				if (entry.path().filename().string().starts_with("session_")) {
					sessions.push_back(entry.path());
				}
			}
			std::ranges::sort(sessions);
			for (std::size_t i = 0; i + kKeepSessions <= sessions.size(); ++i) {
				std::filesystem::remove(sessions[i], error);
			}

			const auto path = g.dir / std::format("session_{}.log"sv, Stamp(true));
			g.session.open(path, std::ios::out | std::ios::trunc);
			logger::info("session log {}"sv, path.string());
		}
	}

	void Start()
	{
		static bool started = false;
		if (started) {
			return;
		}
		started = true;
		OpenSession();
		std::thread(Poll).detach();
	}

	void Note(std::string_view a_text)
	{
		Event(std::format("[{}] -- {}"sv, Stamp(false), a_text));
	}
}
