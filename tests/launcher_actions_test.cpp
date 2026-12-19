// SPDX-License-Identifier: GPL-3.0-or-later
// Drive the desktop event handlers without exporting test hooks from the UI.
#include "../client/multiplayer.h"
#include "../launcher/app.cpp"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <vector>

int main(int argc, char** argv) {
  using namespace mc::launcher;
  if (!SDL_Init(0))
    return 2;
  // When launched as the client, forward the desktop arguments unchanged,
  // limiting the real SDL session to two frames so the test can finish.
  if (argc > 1 && std::string_view(argv[1]) == "--window") {
    const char* client = std::getenv("PLUSMC_TEST_CLIENT");
    const char* output = std::getenv("PLUSMC_TEST_OUTPUT");
    const bool title = argc == 5 && std::string_view(argv[2]) == "--launcher-menu";
    if (!client || !output || argc < 5 || (!title && std::string_view(argv[2]) != "--world") ||
        std::string_view(argv[3]) != "--name" || std::string_view(argv[4]) != "IceTester")
      return 2;
    std::vector<std::string> args{client};
    args.insert(args.end(), argv + 1, argv + argc);
    args.insert(args.end(), {"--frames", "2", "--size", "640x360"});
    if (title)
      args.push_back("--multiplayer-smoke");
    auto* process = start_command(args);
    if (!process)
      return 3;
    int code = -1;
    size_t length = 0;
    void* data = SDL_ReadProcess(process, &length, &code);
    if (data) {
      std::ofstream(output, std::ios::binary).write(static_cast<const char*>(data), length);
      if (code != 0)
        std::cerr.write(static_cast<const char*>(data), length);
    }
    if (title && code == 0) {
      std::string frame(static_cast<const char*>(data), length);
      if (frame.find("2 frame(s)") == std::string::npos ||
          frame.find("world:  ") != std::string::npos)
        code = 4;
    }
    SDL_free(data);
    SDL_DestroyProcess(process);
    SDL_Quit();
    return code;
  }
  if (argc != 13)
    return 2;
  try {
    const std::filesystem::path root = argv[1];
    const std::uint16_t changed_port = static_cast<std::uint16_t>(std::stoul(argv[10]));
    UiState state;
    state.program_path = argv[2];
    state.servers_path = root / "servers.toml";
    state.settings = default_settings();
    state.settings.client_executable = std::filesystem::absolute(argv[0]).string();
    state.settings.offline_name = "IceTester";
    state.settings.cache_path = (root / "player's cache").string();
    auto check = [&](bool ok, const char* step) {
      if (!ok)
        throw std::runtime_error(std::string(step) + " failed. " + state.status);
    };
    const std::string signer_a(64, 'a');
    const std::string signer_b(64, 'b');
    const auto parsed_signers =
        split_verified_signers(signer_a + ", " + signer_b + ", " + signer_a + ", malformed");
    check(parsed_signers.size() == 2 && parsed_signers[0] == signer_a &&
              parsed_signers[1] == signer_b,
          "distinct verified signer parsing deduplicates and rejects malformed hashes");
    check(join_verified_signers(parsed_signers) == signer_a + ", " + signer_b,
          "verified signer list serialization");
    const auto multi_report =
        pj::J::parse("{\"signers\":[{\"signer\":\"" + signer_a + "\"},{\"signer\":\"" + signer_b +
                     "\"},{\"signer\":\"" + signer_a + "\"},{\"signer\":\"not-a-hash\"}]}");
    const auto multi_list = report_verified_signer_list(multi_report);
    check(multi_list.size() == 2 && multi_list[0] == signer_a && multi_list[1] == signer_b,
          "approval/install report exposes every distinct verified signer");
    check(report_verified_signers(multi_report) == signer_a + ", " + signer_b,
          "report signer string keeps all distinct identities");
    auto click = [&](Rect button) {
      handle_mouse_down(&state, 1120, 760, button.x + button.w / 2, button.y + button.h / 2);
      const auto until = SDL_GetTicks() + 30000;
      while (state.operation && SDL_GetTicks() < until) {
        poll_operation(&state);
        SDL_Delay(5);
      }
      check(!state.operation, "operation timeout");
    };
    const auto controls = make_layout(1120, 760);
    click(controls.profile);
    check(state.profile_open, "profile menu");
    click(controls.signin);
    check(!state.login && !state.login_error.empty() && state.status_error, "missing app ID");
    state.login.emplace();
    auto cancelled = state.login->cancelled;
    std::promise<mc::account::Login> pending;
    state.login_task = pending.get_future();
    click(controls.signin);
    mc::account::Login result;
    result.profile = {"OnlineFox", "1234567890abcdef1234567890abcdef", "test-only",
                      std::time(nullptr) + 120};
    pending.set_value(result);
    check(*cancelled && poll_login(&state) && !mc::account::current().valid(),
          "cancel pending sign-in");
    state.login.emplace();
    std::promise<mc::account::Login> accepted;
    state.login_task = accepted.get_future();
    accepted.set_value(result);
    check(poll_login(&state) && core_player_name(state) == "OnlineFox", "verified profile");
    start_operation(&state, OperationKind::Client, nullptr);
    check(!state.operation && state.status.find("bundled") != std::string::npos,
          "custom client refusal");
    click(controls.signin);
    check(mc::account::current().token.empty() && core_player_name(state) == "IceTester",
          "sign out");
    mc::account::current() = result.profile;
    mc::account::current().expires = 1;
    check(poll_login(&state) && mc::account::current().token.empty() && state.profile_open,
          "profile expired");
    click(controls.profile);
    for (int width : {900, 1120})
      for (int height : {700, 760}) {
        const auto layout = make_work_layout(View::Content, width, height);
        const auto& panel = layout.revisions;
        check(panel.y >= kTopbarHeight + 90 && panel.y + panel.h <= height - 40 &&
                  layout.content_rollback.y >= panel.y + 70 + 4 * 42 + 30 &&
                  layout.content_remove.x + layout.content_remove.w <= panel.x + panel.w - 18,
              "revision controls clear all five rows and the panel edge");
      }
    click(controls.activity);
    check(state.activity_open, "open activity");
    click(controls.activity);
    click(controls.nav[2]);
    check(state.view == View::Settings, "settings navigation");
    click(controls.nav[0]);
    state.settings_path = root / "launcher.toml";
    const auto home = make_work_layout(View::Home, 1120, 760);
    click(home.landscapes[1]);
    Settings persisted;
    std::string error;
    check(load_settings(state.settings_path, &persisted, &error) &&
              persisted.theme == Theme::ShallowBlue,
          "Twilight persisted");
    click(home.landscapes[0]);
    check(state.settings.theme == Theme::Default, "Autumn restored");
    state.settings_path.clear();
    click(make_work_layout(View::Home, 1120, 760).play);
    check(!state.status_error && state.view == View::Home && state.servers.servers.empty(),
          "client title, Multiplayer click and Escape");
    click(make_layout(1120, 760).nav[1]);
    check(state.view == View::Content, "Mods navigation");
    using namespace mc::client;
    check(save_servers(state.servers_path, {}, &error), "empty list");
    MenuState menu;
    Multiplayer game(menu, nullptr, 960, 600, root / "launcher.toml");
    game.open();
    auto press = [&](int index) {
      auto button = menu_layout(960, 600, menu.screen, menu.dialog).buttons[index];
      SDL_Event event{};
      event.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
      event.button.button = SDL_BUTTON_LEFT;
      event.button.x = button.x + button.w / 2;
      event.button.y = button.y + button.h / 2;
      return game.event(event);
    };
    auto key = [&](SDL_Keycode code) {
      SDL_Event event{};
      event.type = SDL_EVENT_KEY_DOWN;
      event.key.key = code;
      return game.event(event);
    };
    auto type = [&](const char* text) {
      SDL_Event event{};
      event.type = SDL_EVENT_TEXT_INPUT;
      event.text.text = text;
      game.event(event);
    };
    auto wait = [&] {
      const auto until = SDL_GetTicks() + 30000;
      while (menu.busy && SDL_GetTicks() < until) {
        game.poll();
        SDL_Delay(5);
      }
      check(!menu.busy, "join timeout");
      state.status = menu.status;
    };
    check(menu.servers.empty() && !menu_button_enabled(menu, 0), "empty in-game list");
    press(2);
    type("Ice");
    key(SDLK_TAB);
    type("localhost:65536");
    press(0);
    check(menu.dialog == ServerDialog::Add && !menu.status.empty(), "invalid port");
    key(SDLK_ESCAPE);
    press(2);
    type("Ice");
    key(SDLK_TAB);
    type("[::1]:25566");
    press(0);
    check(menu.server == 0 && menu.servers[0].address == "[::1]:25566", "add IPv6 server");
    press(3);
    type(" World");
    press(0);
    check(menu.servers[0].name == "Ice World", "edit server");
    press(4);
    key(SDLK_ESCAPE);
    check(menu.servers.size() == 1, "cancel deletion");
    press(4);
    press(0);
    check(menu.servers.empty() && press(6), "delete and cancel");
    game.open();
    const auto optional = std::string("127.0.0.1:") + argv[6];
    for (bool cancel : {true, false}) {
      press(1);
      type(optional.c_str());
      press(0);
      wait();
      check(menu.dialog == ServerDialog::Optional, "optional pack prompt");
      press(cancel ? 1 : 0);
      wait();
      check(menu.dialog == ServerDialog::None && menu.servers.empty() &&
                (cancel || menu.status == "Client closed cleanly."),
            "optional pack choice");
    }
    const auto address = std::string("127.0.0.1:") + argv[3];
    press(1);
    type(address.c_str());
    key(SDLK_RETURN);
    wait();
    check(menu.status.find("Save this server") != std::string::npos && menu.servers.empty() &&
              load_servers(state.servers_path, &state.servers, &error) &&
              state.servers.servers.empty(),
          "direct join respects required mods without saving");
    press(2);
    type("Test");
    key(SDLK_TAB);
    type(address.c_str());
    press(0);
    press(5);
    wait();
    check(menu.servers.size() == 1 && menu.servers[0].status == "Mods required", "refresh");
    key(SDLK_DOWN);
    key(SDLK_RETURN);
    wait();
    check(menu.status.find("Mods required") != std::string::npos &&
              menu.dialog == ServerDialog::None,
          "required pack refuses vanilla");
    check(load_servers(state.servers_path, &state.servers, &error) &&
              selected_server(state.servers),
          "load selected server");
    auto& server = *selected_server(state.servers);
    const auto profile = server_profile_path(state.settings.cache_path, server);
    check(server.pack_required && server.pack_sha256 == argv[5] &&
              !std::filesystem::exists(profile),
          "review before installing");
    const auto buttons = make_work_layout(View::Content, 1120, 760);
    check(work_hit(buttons, View::Content, buttons.content_catalog.x + 2,
                   buttons.content_catalog.y + 2) == Action::Catalog,
          "catalog picker hit");
    check(work_hit(buttons, View::Content, buttons.content_catalog_key.x + 2,
                   buttons.content_catalog_key.y + 2) == Action::CatalogKey,
          "catalog root-key picker hit");
    click(buttons.content_install);
    check(state.status_error && state.status.find("public key") != std::string::npos &&
              !std::filesystem::exists(profile),
          "missing key refusal");
    // Supply the OS picker's result. Everything after the callback is real.
    state.dialog = DialogTarget::AuthorKey;
    state.dialog_server = server_key(server);
    const char* files[] = {argv[4], nullptr};
    dialog_callback(nullptr, files, 0);
    receive_dialog(&state);
    ServerStore saved;
    check(load_servers(state.servers_path, &saved, &error) && selected_server(saved) &&
              selected_server(saved)->author_keys.size() == 1 &&
              selected_server(saved)->author_keys.front() == argv[4],
          "per-server key persistence");
    // Duplicate trust entries are refused; a second key persists; clearing
    // removes every trusted key; re-adding restores the single-key baseline.
    state.dialog = DialogTarget::AuthorKey;
    state.dialog_server = server_key(server);
    const char* duplicate_keys[] = {argv[4], nullptr};
    dialog_callback(nullptr, duplicate_keys, 0);
    receive_dialog(&state);
    check(state.status_error && state.status.find("already trusted") != std::string::npos &&
              load_servers(state.servers_path, &saved, &error) && selected_server(saved) &&
              selected_server(saved)->author_keys.size() == 1,
          "duplicate trusted key is refused");
    const std::filesystem::path second_key = root / "second-author.pub.pem";
    std::filesystem::copy_file(argv[4], second_key,
                               std::filesystem::copy_options::overwrite_existing);
    state.dialog = DialogTarget::AuthorKey;
    state.dialog_server = server_key(server);
    const char* second_keys[] = {second_key.c_str(), nullptr};
    dialog_callback(nullptr, second_keys, 0);
    receive_dialog(&state);
    check(!state.status_error && load_servers(state.servers_path, &saved, &error) &&
              selected_server(saved) && selected_server(saved)->author_keys.size() == 2 &&
              selected_server(saved)->author_keys[0] == argv[4] &&
              selected_server(saved)->author_keys[1] == second_key.string(),
          "multi-key trust persists across save/load");
    handle_action(&state, Action::ClearAuthorKeys, nullptr);
    check(!state.status_error && load_servers(state.servers_path, &saved, &error) &&
              selected_server(saved) && selected_server(saved)->author_keys.empty(),
          "clear removes all trusted keys for a server");
    state.dialog = DialogTarget::AuthorKey;
    state.dialog_server = server_key(server);
    const char* restored_keys[] = {argv[4], nullptr};
    dialog_callback(nullptr, restored_keys, 0);
    receive_dialog(&state);
    check(!state.status_error && load_servers(state.servers_path, &saved, &error) &&
              selected_server(saved) &&
              selected_server(saved)->author_keys == std::vector<std::string>{argv[4]},
          "trusted key can be added again after clearing");
    state.signers_open = false;
    handle_action(&state, Action::InspectSigners, nullptr);
    check(state.signers_open, "full signer fingerprints can be inspected");
    state.signers_open = false;
    state.dialog = DialogTarget::Catalog;
    state.dialog_server = server_key(server);
    const char* catalogs[] = {argv[7], nullptr};
    dialog_callback(nullptr, catalogs, 0);
    receive_dialog(&state);
    state.dialog = DialogTarget::CatalogKey;
    state.dialog_server = server_key(server);
    const char* roots[] = {argv[8], nullptr};
    dialog_callback(nullptr, roots, 0);
    receive_dialog(&state);
    check(load_servers(state.servers_path, &saved, &error) && selected_server(saved) &&
              selected_server(saved)->catalog == argv[7] &&
              selected_server(saved)->catalog_key == argv[8],
          "per-server catalog persistence");
    game.open();
    key(SDLK_DOWN);
    press(3);
    type(" Renamed");
    press(0);
    check(load_servers(state.servers_path, &saved, &error) && selected_server(saved) &&
              selected_server(saved)->author_keys.size() == 1 &&
              selected_server(saved)->author_keys.front() == argv[4],
          "rename preserves key");
    press(3);
    key(SDLK_TAB);
    key(SDLK_BACKSPACE);
    type(address.back() == '1' ? "2" : "1");
    press(0);
    check(load_servers(state.servers_path, &saved, &error) && selected_server(saved) &&
              selected_server(saved)->author_keys.empty() &&
              selected_server(saved)->pack_sha256.empty(),
          "changing address resets key and pack");
    check(save_servers(state.servers_path, state.servers, &error), "restore test profile");
    click(buttons.content_install);
    check(!state.status_error && server.pack_required && active_revision(profile) == argv[5],
          "install");
    check(server.pack_signer == argv[12], "verified signer stored after install");
    click(buttons.content_rollback);
    check(!state.status_error && active_revision(profile) == argv[5],
          "single revision rollback disabled");
    click(buttons.content_check);
    check(!state.status_error && active_revision(profile) == server.pack_sha256, "recheck");
    std::filesystem::rename(root / "install", root / "saved-install");
    auto join = [&] {
      game.open();
      key(SDLK_DOWN);
      press(0);
      wait();
      check(load_servers(state.servers_path, &saved, &error) && selected_server(saved),
            "load after join");
      server = *selected_server(saved);
    };
    join();
    check(state.status.find("--prepare-assets") != std::string::npos &&
              server.last_played_at == 0 && active_revision(profile) == argv[5],
          "missing asset refusal");
    std::cout << "Play reported missing assets and preserved the profile." << std::endl;
    std::filesystem::rename(root / "saved-install", root / "install");
    join();
    check(!state.status_error && server.last_played_at > 0 && active_revision(profile) == argv[5],
          "play installed pack");
    // Real engine and real client, with an in-memory synthetic identity and an offline server.
    // Both must consume exactly their own record from the same pipe.
    mc::account::current() = result.profile;
    auto command = core_join_command(state, server);
    command.insert(command.end(),
                   {"--accept", "--expect-revision", server.pack_sha256, "--key", argv[4],
                    "--launch", std::getenv("PLUSMC_TEST_CLIENT"), "--launch-arg", "--window",
                    "--launch-arg", "--world", "--launch-arg", "--frames", "--launch-arg", "2",
                    "--launch-arg", "--name", "--launch-arg", "OnlineFox"});
    auto* child = start_command(command, 2);
    check(child != nullptr, "profile pipe");
    int status = -1;
    size_t size = 0;
    auto* data = static_cast<char*>(SDL_ReadProcess(child, &size, &status));
    std::string report(data ? data : "", size);
    SDL_free(data);
    SDL_DestroyProcess(child);
    mc::account::current() = {};
    if (status != 0)
      std::cerr << report;
    check(status == 0 && report.find("2 frame(s)") != std::string::npos &&
              report.find("test-only") == std::string::npos,
          "engine and client profile handoff");
    click(buttons.content_remove);
    check(!state.status_error && active_revision(profile).empty() &&
              installed_revisions(profile).empty(),
          "remove");
    // A second profile exercises the UI approval flow through the real engine.
    ServerProfile changed;
    changed.name = "Changed";
    changed.host = "127.0.0.1";
    changed.port = changed_port;
    changed.author_keys = {argv[4]};
    changed.catalog = argv[9];
    changed.catalog_key = argv[8];
    state.servers.servers.push_back(changed);
    state.servers.selected = server_key(changed);
    navigate(&state, View::Content);
    check(persist_servers(&state), "add changed server");
    const auto changed_layout = make_work_layout(View::Content, 1120, 760);
    click(changed_layout.content_check);
    check(state.status_error && state.status.find("revoked this author") != std::string::npos &&
              !state.approval_pending && state.servers.servers.back().pack_sha256.empty(),
          "UI catalog revocation refusal at probe");
    state.servers.servers.back().catalog = argv[7];
    check(persist_servers(&state), "save valid catalog");
    click(changed_layout.content_check);
    check(!state.status_error && state.servers.servers.back().pack_sha256 == argv[11] &&
              state.servers.servers.back().pack_id == "com.example.modtest.changed",
          "changed server probe with valid catalog");
    const auto changed_profile =
        server_profile_path(state.settings.cache_path, state.servers.servers.back());
    state.servers.servers.back().catalog = argv[9];
    check(persist_servers(&state), "save revoked catalog");
    click(changed_layout.content_install);
    check(state.status_error && state.status.find("revoked this author") != std::string::npos &&
              !state.approval_pending && active_revision(changed_profile).empty(),
          "UI catalog revocation refusal at install");
    state.servers.servers.back().catalog = argv[7];
    check(persist_servers(&state), "restore valid catalog");
    click(changed_layout.content_install);
    check(state.status_error && state.approval_pending &&
              state.status.find("approval") != std::string::npos,
          "identity change requires explicit approval in UI");
    check(state.approval_signers.size() == 1 && state.approval_signers.front() == argv[12],
          "approval prompt carries the verified report signer");
    check(active_revision(changed_profile).empty(), "unapproved identity change not activated");
    click(changed_layout.content_cancel);
    check(!state.approval_pending && state.status == "Trust change cancelled." &&
              active_revision(changed_profile).empty(),
          "cancel trust approval");
    click(changed_layout.content_install);
    check(state.approval_pending, "approval required again");
    // Render the real approval overlay and verify that the complete 64-hex
    // signer fingerprint reaches the rasterizer, is not truncated, stays
    // inside the panel, and produces ink in every 8-character segment.
    {
      const std::string fingerprint = argv[12];
      const std::string first = fingerprint.substr(0, 32);
      const std::string second = fingerprint.substr(32);
      check(fingerprint.size() == 64 && first.size() == 32 && second.size() == 32,
            "approval signer fingerprint length");
      for (const int width : {900, 1120}) {
        const int height = width == 900 ? 700 : 760;
        const std::filesystem::path trace_path = root / "approval-render.tsv";
        std::filesystem::remove(trace_path);
#ifdef _WIN32
        _putenv_s("PLUSMC_LAUNCHER_TEXT_TRACE", trace_path.string().c_str());
#else
        setenv("PLUSMC_LAUNCHER_TEXT_TRACE", trace_path.c_str(), 1);
#endif
        SDL_Surface* surface = SDL_CreateSurface(width, height, SDL_PIXELFORMAT_ARGB8888);
        check(surface != nullptr, "approval render surface");
        SDL_Renderer* renderer = SDL_CreateSoftwareRenderer(surface);
        check(renderer != nullptr, "approval render software renderer");
        text_renderer().init(renderer);
        state.signers_open = true;
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 0xFF);
        SDL_RenderClear(renderer);
        const Layout layout = make_layout(width, height);
        draw_ui(renderer, layout, state);
        SDL_RenderPresent(renderer);
        struct DrawnText {
          int x = 0;
          int y = 0;
          int style = 0;
          std::string text;
        };
        std::vector<DrawnText> drawn;
        std::ifstream trace(trace_path);
        check(trace.good(), "approval render text trace");
        std::string line;
        while (std::getline(trace, line)) {
          std::istringstream fields(line);
          DrawnText record;
          if (!(fields >> record.x >> record.y >> record.style) || fields.get() != '\t')
            continue;
          std::getline(fields, record.text);
          drawn.push_back(std::move(record));
        }
        const DrawnText* first_record = nullptr;
        const DrawnText* second_record = nullptr;
        for (const auto& record : drawn) {
          if (record.text == first && first_record == nullptr && second_record == nullptr)
            first_record = &record;
          else if (record.text == second && first_record != nullptr && second_record == nullptr)
            second_record = &record;
        }
        check(first_record != nullptr && second_record != nullptr,
              "approval overlay renders both halves of the full signer fingerprint");
        const auto panel = Rect{40, 96, width - 80, height - 136};
        const Palette palette =
            make_palette(state.settings.theme, effective_accent(state.settings));
        for (const DrawnText* record : {first_record, second_record}) {
          const int text_width = string_width(record->text, record->style);
          const int text_height = string_height(record->style);
          check(record->text.find("...") == std::string::npos,
                "approval fingerprint is not truncated");
          check(record->x >= panel.x + 20 && record->x + text_width <= panel.x + panel.w - 20 &&
                    record->y >= panel.y + 50 && record->y + text_height <= panel.y + panel.h - 20,
                "approval fingerprint stays inside the overlay panel");
          for (int segment = 0; segment < 4; ++segment) {
            const std::string prefix =
                record->text.substr(0, static_cast<std::size_t>(segment) * 8);
            const int segment_x = record->x + string_width(prefix, record->style);
            const int segment_width = string_width(
                record->text.substr(static_cast<std::size_t>(segment) * 8, 8), record->style);
            int ink = 0;
            for (int py = record->y; py < record->y + text_height; ++py) {
              for (int px = segment_x; px < segment_x + segment_width; ++px) {
                Uint8 r = 0, g = 0, b = 0, a = 0;
                if (px >= 0 && py >= 0 && px < width && py < height &&
                    SDL_ReadSurfacePixel(surface, px, py, &r, &g, &b, &a) &&
                    (r != palette.panel.r || g != palette.panel.g || b != palette.panel.b))
                  ++ink;
              }
            }
            check(ink > 0, "approval fingerprint segment is visibly rendered");
          }
        }
        text_renderer().shutdown();
        SDL_DestroyRenderer(renderer);
        SDL_DestroySurface(surface);
        state.signers_open = false;
      }
#ifdef _WIN32
      _putenv_s("PLUSMC_LAUNCHER_TEXT_TRACE", "");
#else
      unsetenv("PLUSMC_LAUNCHER_TEXT_TRACE");
#endif
    }
    click(changed_layout.content_approve);
    check(!state.status_error && active_revision(changed_profile) == argv[11],
          "approved install activates");
    check(state.servers.servers.back().pack_signer == argv[12],
          "approved install stores verified signer");
  } catch (const std::exception& error) {
    std::cerr << error.what() << std::endl;
    SDL_Quit();
    return 1;
  }
  SDL_Quit();
  std::cout << "Desktop review, key selection callback, install, check, Play and removal passed."
            << std::endl;
  return 0;
}
