#include "cef/uam_cef_app.h"
#include "cef/uam_cef_client.h"
#include "cef/uam_cef_command_line_config.h"
#include "cef/uam_cef_renderer_app.h"
#include "cef/uam_cef_security.h"
#include "cef/uam_window_chrome.h"
#include "cef/ui_asset_snapshot.h"
#include "include/views/cef_label_button.h"
#include "include/views/cef_panel.h"
#include "include/views/cef_box_layout.h"
#include "include/views/cef_button_delegate.h"
#include "include/wrapper/cef_byte_read_handler.h"
#include "common/paths/path_utils.h"
#include "common/platform/platform_services.h"
#include "common/utils/io_utils.h"
#include "common/utils/diagnostic_log.h"

#include "include/cef_browser.h"
#include "include/cef_command_line.h"
#include "include/cef_image.h"
#include "include/cef_parser.h"
#include "include/cef_path_util.h"
#include "include/views/cef_browser_view.h"
#include "include/views/cef_fill_layout.h"
#include "include/views/cef_window.h"
#include "include/wrapper/cef_stream_resource_handler.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <vector>

namespace
{
	class UamUiSchemeHandlerFactory final : public CefSchemeHandlerFactory
	{
	  public:
		explicit UamUiSchemeHandlerFactory(const std::filesystem::path& root)
		{
			const auto started = std::chrono::steady_clock::now();
			try { m_assets.emplace(root); }
			catch (const std::exception& error)
			{
				uam::diagnostics::Write(std::string("[UI recovery] Asset snapshot failed: ") + error.what());
			}
			uam::diagnostics::Write("[performance] startup UI asset snapshot took " +
			    std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()) +
			    " ms; ready=" + (m_assets.has_value() ? "yes" : "no") + ".");
		}

		CefRefPtr<CefResourceHandler> Create(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
		                                      const CefString& scheme_name,
		                                      CefRefPtr<CefRequest> request) override
		{
			if (request == nullptr || !uam::strings::EqualsIgnoreCase(scheme_name.ToString(), "uam") ||
			    request->GetMethod().ToString() != "GET")
			{
				return nullptr;
			}
			const std::optional<std::filesystem::path> relative = uam::cef::TrustedUiResourceRelativePath(request->GetURL().ToString());
			if (!relative) return nullptr;
			const std::string key = relative->generic_string();
			const std::string* bytes = m_assets ? m_assets->Find(key) : nullptr;
			if (!m_assets && key == "index.html") bytes = &m_startupFailure;
			if (!bytes) return nullptr;
			// The reader retains this factory, so its immutable bytes outlive pending requests.
			CefRefPtr<CefStreamReader> stream = CefStreamReader::CreateForHandler(new CefByteReadHandler(
			    reinterpret_cast<const unsigned char*>(bytes->data()), bytes->size(), this));
			std::string extension = relative->extension().string();
			if (!extension.empty() && extension.front() == '.') extension.erase(0, 1);
			CefString mime = CefGetMimeType(extension);
			if (mime.empty()) mime = "application/octet-stream";
			CefResponse::HeaderMap headers;
			headers.emplace("Content-Security-Policy", uam::cef::ContentSecurityPolicyForUiResource(key));
			headers.emplace("X-Content-Type-Options", "nosniff");
			headers.emplace("Cache-Control", "no-cache");
			return new CefStreamResourceHandler(200, "OK", mime, headers, stream);
		}

	  private:
		std::optional<uam::cef::UiAssetSnapshot> m_assets;
		const std::string m_startupFailure = "<!doctype html><html><body style='background:#000;color:#fff;padding:24px;font:14px system-ui'><h1 style='font-size:16px'>The installed interface could not load.</h1><p>Close UAM and install it again.</p><p>Your saved chats are kept in the data folder.</p></body></html>";
		IMPLEMENT_REFCOUNTING(UamUiSchemeHandlerFactory);
	};

	CefRefPtr<CefImage> LoadUamWindowIcon(std::size_t target_dip_size = 0)
	{
		CefString exe_dir_string;
		if (!CefGetPath(PK_DIR_EXE, exe_dir_string))
		{
			return nullptr;
		}

		const std::filesystem::path exe_dir = uam::paths::PathFromUtf8(exe_dir_string.ToString());
		const std::vector<std::filesystem::path> icon_paths = {
		    exe_dir / "app_icon.png",
		    uam::paths::LexicallyNormalPath(exe_dir / ".." / "Resources" / "app_icon.png"),
		};

		for (const std::filesystem::path& icon_path : icon_paths)
		{
			if (!uam::paths::PathExistsNoThrow(icon_path))
			{
				continue;
			}

			std::string bytes;
			if (!uam::io::TryReadBinaryFile(icon_path, bytes))
			{
				continue;
			}
			if (bytes.empty())
			{
				continue;
			}

			CefRefPtr<CefImage> image = CefImage::CreateImage();
			if (image != nullptr && image->AddPNG(1.0f, bytes.data(), bytes.size()))
			{
				if (target_dip_size == 0) return image;
				const std::size_t source_size = std::max(image->GetWidth(), image->GetHeight());
				if (source_size == 0) continue;
				CefRefPtr<CefImage> window_icon = CefImage::CreateImage();
				const float scale = static_cast<float>(source_size) / static_cast<float>(target_dip_size);
				if (window_icon != nullptr && window_icon->AddPNG(scale, bytes.data(), bytes.size()) &&
				    std::max(window_icon->GetWidth(), window_icon->GetHeight()) == target_dip_size)
					return window_icon;
			}
		}

		return nullptr;
	}

	class UamRootWindowDelegate : public CefWindowDelegate, public CefBrowserViewDelegate, public CefButtonDelegate
	{
	  public:
		explicit UamRootWindowDelegate(const CefRect& initial_bounds) : m_initialBounds(initial_bounds)
		{
		}

		void SetBrowserView(CefRefPtr<CefBrowserView> browser_view)
		{
			m_browserView = browser_view;
		}

		void SetClient(CefRefPtr<UamCefClient> client) { m_client = client; }

		/// Native fallback is painted by the browser process, even when the renderer cannot run.
		void ShowRecovery(bool visible)
		{
			if (!m_recoveryPanel || !m_browserView) return;
			if (m_client) m_client->SetWindowRecoveryMode(visible);
			m_recoveryPanel->SetBackgroundColor(0xFF000000);
			m_browserView->SetVisible(!visible);
			m_recoveryPanel->SetVisible(visible);
			if (CefRefPtr<CefWindow> window = m_browserView->GetWindow()) window->Layout();
			if (visible) m_recoveryButton->RequestFocus();
		}

		void OnThemeChanged(CefRefPtr<CefView> view) override
		{
			view->SetBackgroundColor(0xFF000000);
		}

		void OnButtonPressed(CefRefPtr<CefButton> button) override
		{
			// Windows has no system frame, so recovery keeps a native way to close the window.
			if (m_closeButton && button->IsSame(m_closeButton))
			{
				if (m_browserView)
					if (CefRefPtr<CefWindow> window = m_browserView->GetWindow()) window->Close();
				return;
			}
			if (m_client) m_client->ReloadInterface();
		}

		bool OnAccelerator(CefRefPtr<CefWindow> window, int command_id) override
		{
			(void)window;
			if (command_id != MENU_ID_USER_FIRST || !m_client) return false;
			m_client->ReloadInterface();
			return true;
		}

		void OnWindowCreated(CefRefPtr<CefWindow> window) override
		{
			CEF_REQUIRE_UI_THREAD();

			window->SetTitle("Universal Agent Manager");
			if (CefRefPtr<CefImage> icon = LoadUamWindowIcon())
			{
				window->SetWindowAppIcon(icon);
			}
			// CEF rejects title-bar images whose largest dimension is not 16 DIP.
			if (CefRefPtr<CefImage> icon = LoadUamWindowIcon(16))
			{
				window->SetWindowIcon(icon);
				const CefRefPtr<CefImage> applied = window->GetWindowIcon();
				if (applied != nullptr)
					uam::diagnostics::Write("[UI startup] Title icon applied at " + std::to_string(applied->GetWidth()) + "x" +
					                        std::to_string(applied->GetHeight()) + " DIP.");
				else
					uam::diagnostics::Write("[UI startup] CEF rejected the title icon.");
			}

			window->SetToFillLayout();

			if (m_browserView)
			{
				window->AddChildView(m_browserView);
			}

			m_recoveryPanel = CefPanel::CreatePanel(nullptr);
			m_recoveryPanel->SetBackgroundColor(0xFF000000);
			CefBoxLayoutSettings layout;
			layout.horizontal = false;
			// Recovery content clears the 44 px strip where macOS draws the traffic lights.
			const int top_inset = uam::cef::kCustomWindowChrome ? 24 + static_cast<int>(uam::cef::kWindowStripHeight) : 24;
			layout.inside_border_insets = CefInsets(top_inset, 24, 24, 24);
			layout.between_child_spacing = 12;
			layout.main_axis_alignment = CEF_AXIS_ALIGNMENT_START;
			layout.cross_axis_alignment = CEF_AXIS_ALIGNMENT_START;
			m_recoveryPanel->SetToBoxLayout(layout);
			CefRefPtr<CefLabelButton> title = CefLabelButton::CreateLabelButton(this, "The interface could not load.");
			title->SetEnabled(false);
			title->SetTextColor(CEF_BUTTON_STATE_DISABLED, 0xFFFFFFFF);
			m_recoveryPanel->AddChildView(title);
			CefRefPtr<CefLabelButton> detail = CefLabelButton::CreateLabelButton(this, "Active sessions keep running, but reloading may lose unsaved drafts.");
			detail->SetEnabled(false);
			detail->SetTextColor(CEF_BUTTON_STATE_DISABLED, 0xFFFFFFFF);
			m_recoveryPanel->AddChildView(detail);
			m_recoveryButton = CefLabelButton::CreateLabelButton(this, "Reload interface (Ctrl+Shift+R)");
			m_recoveryButton->SetTextColor(CEF_BUTTON_STATE_NORMAL, 0xFFFFFFFF);
			m_recoveryButton->SetTextColor(CEF_BUTTON_STATE_HOVERED, 0xFFFFFFFF);
			m_recoveryButton->SetTextColor(CEF_BUTTON_STATE_PRESSED, 0xFFFFFFFF);
			m_recoveryPanel->AddChildView(m_recoveryButton);
#if defined(_WIN32)
			m_closeButton = CefLabelButton::CreateLabelButton(this, "Close UAM");
			m_closeButton->SetTextColor(CEF_BUTTON_STATE_NORMAL, 0xFFFFFFFF);
			m_closeButton->SetTextColor(CEF_BUTTON_STATE_HOVERED, 0xFFFFFFFF);
			m_closeButton->SetTextColor(CEF_BUTTON_STATE_PRESSED, 0xFFFFFFFF);
			m_recoveryPanel->AddChildView(m_closeButton);
#endif
			m_recoveryPanel->SetVisible(false);
			window->AddChildView(m_recoveryPanel);
			window->SetAccelerator(MENU_ID_USER_FIRST, 'R', true, true, false, true);
			window->Show();
		}

		void OnWindowDestroyed(CefRefPtr<CefWindow> /*window*/) override
		{
			CEF_REQUIRE_UI_THREAD();
			m_browserView = nullptr;
			m_recoveryButton = nullptr;
			m_closeButton = nullptr;
			m_recoveryPanel = nullptr;
			m_client = nullptr;
		}

		CefRect GetInitialBounds(CefRefPtr<CefWindow> /*window*/) override
		{
			return m_initialBounds;
		}

		bool CanClose(CefRefPtr<CefWindow> /*window*/) override
		{
			CEF_REQUIRE_UI_THREAD();

			if (!m_browserView)
			{
				return true;
			}

			CefRefPtr<CefBrowser> browser = m_browserView->GetBrowser();
			if (!browser)
			{
				return true;
			}

			return browser->GetHost()->TryCloseBrowser();
		}

		bool IsFrameless(CefRefPtr<CefWindow> /*window*/) override { return uam::cef::kCustomWindowChrome; }

		void OnWindowFullscreenTransition(CefRefPtr<CefWindow> /*window*/, bool is_completed) override
		{
			if (!is_completed || !m_browserView) return;
			if (const CefRefPtr<CefBrowser> browser = m_browserView->GetBrowser())
				if (const CefRefPtr<CefFrame> frame = browser->GetMainFrame())
					frame->ExecuteJavaScript("window.dispatchEvent(new Event('uam-window-changed'));", frame->GetURL(), 0);
		}

		// Native macOS traffic lights stay on and centre at half this height, inside React's strip.
		bool WithStandardWindowButtons(CefRefPtr<CefWindow> /*window*/) override
		{
#if defined(__APPLE__)
			return true;
#else
			return false;
#endif
		}

		bool GetTitlebarHeight(CefRefPtr<CefWindow> /*window*/, float* titlebar_height) override
		{
			if (!uam::cef::kCustomWindowChrome) return false;
			*titlebar_height = uam::cef::kWindowStripHeight;
			return true;
		}

		cef_runtime_style_t GetWindowRuntimeStyle() override
		{
			return CEF_RUNTIME_STYLE_ALLOY;
		}

		cef_runtime_style_t GetBrowserRuntimeStyle() override
		{
			return CEF_RUNTIME_STYLE_ALLOY;
		}

	  private:
		CefRect m_initialBounds;
		CefRefPtr<CefBrowserView> m_browserView;
		CefRefPtr<CefLabelButton> m_recoveryButton;
		CefRefPtr<CefLabelButton> m_closeButton;
		CefRefPtr<CefPanel> m_recoveryPanel;
		CefRefPtr<UamCefClient> m_client;

		IMPLEMENT_REFCOUNTING(UamRootWindowDelegate);
	};

	CefRefPtr<CefSchemeHandlerFactory> g_uiSchemeHandlerFactory;
} // namespace

CefRefPtr<CefSchemeHandlerFactory> uam::cef::UiSchemeHandlerFactory()
{
	return g_uiSchemeHandlerFactory;
}

// Forward declaration — Application owns AppState and provides access to the browser ref.
// We use a global pointer set by Application::InitializeCef().
// This keeps the CEF layer decoupled from Application's header.
namespace uam_cef_globals
{
	extern uam::AppState* g_app_state;
	extern CefRefPtr<UamCefClient> g_client;
} // namespace uam_cef_globals

void UamCefApp::FailStartup(const std::string& error)
{
	if (m_onFatalStartup)
	{
		m_onFatalStartup(error);
		return;
	}
	uam::diagnostics::Write("[CEF] " + error);
}

void UamCefApp::OnBeforeCommandLineProcessing(const CefString& process_type, CefRefPtr<CefCommandLine> command_line)
{
	if (command_line == nullptr)
	{
		return;
	}

	// UAM forwards its command line to CEF, so without this filter any launch could open a DevTools port that lets a local
	// process drive the UI. Only explicit test runs (UAM_TEST_ALLOW_REMOTE_DEBUGGING=1, set by scripts/perf_driven.py) keep it.
	CefCommandLine::SwitchMap switches;
	command_line->GetSwitches(switches);
	std::vector<std::string> switch_names;
	for (const auto& entry : switches)
	{
		switch_names.push_back(entry.first.ToString());
	}
	const char* test_env_value = std::getenv(uam::cef::kTestRemoteDebuggingEnv);
	const bool test_run = test_env_value != nullptr && std::string(test_env_value) == "1";
	const std::vector<std::string> dropped = uam::cef::RemoteDebuggingSwitchesToDrop(switch_names, test_env_value);
	if (!dropped.empty())
	{
		// CefCommandLine cannot remove a switch, so rebuild it without the dropped ones; switch order does not matter to Chromium.
		CefCommandLine::ArgumentList arguments;
		command_line->GetArguments(arguments);
		command_line->Reset();
		for (const auto& entry : switches)
		{
			const std::string name = entry.first.ToString();
			if (std::find(dropped.begin(), dropped.end(), name) != dropped.end())
			{
				continue;
			}
			if (entry.second.empty())
			{
				command_line->AppendSwitch(entry.first);
			}
			else
			{
				command_line->AppendSwitchWithValue(entry.first, entry.second);
			}
		}
		for (const auto& argument : arguments)
		{
			command_line->AppendArgument(argument);
		}
		if (process_type.empty())
		{
			std::string names;
			for (const std::string& name : dropped)
			{
				names += (names.empty() ? "" : ",") + name;
			}
			uam::diagnostics::Write(test_run ? "[CEF] Ignored --remote-debugging-address; DevTools stays on 127.0.0.1."
			                                 : "[CEF] Ignored remote debugging switches outside an explicit test run: " + names);
		}
	}

#if defined(_WIN32)
	if (process_type.empty())
	{
		// Chromium leaves the Windows network service unsandboxed unless NetworkServiceSandbox is on; with it, the service runs
		// in an AppContainer at low integrity (not on ARM64 or before Windows 10 20H1). Chromium reads one --enable-features
		// value, so merge into any value already given; appending a switch again replaces the value Chromium reads.
		// Subprocesses receive the feature from the browser process.
		const std::string enabled_features = command_line->GetSwitchValue("enable-features").ToString();
		const std::string merged_features = uam::cef::AddFeatureToList(enabled_features, uam::cef::kNetworkServiceSandboxFeature);
		if (merged_features != enabled_features)
		{
			command_line->AppendSwitchWithValue("enable-features", merged_features);
		}
		uam::diagnostics::Write(std::string("[CEF] Requested the Windows network service sandbox (") + uam::cef::kNetworkServiceSandboxFeature + ").");
	}
#endif

	if (process_type.empty())
	{
		// Merged like the feature above; the frame's sandbox and policy cannot stop focus(), select() or showModal().
		const std::string enabled_features = command_line->GetSwitchValue("enable-features").ToString();
		command_line->AppendSwitchWithValue("enable-features", uam::cef::AddFeatureToList(enabled_features, uam::cef::kFrameFocusFeature));
	}

#if defined(__APPLE__)
	// Disable Chromium features that trigger an EXC_BREAKPOINT / SIGTRAP crash
	// on macOS 26.x (beta).  The crash manifests as NSApplication receiving a
	// message with the selector "%s" (an unsubstituted format-string placeholder)
	// from ChromeWebAppShortcutCopierMain — a Chromium internal worker that
	// handles OS-level web-app shortcut creation.  UAM does not use web-app
	// shortcuts, so these features can be disabled without functional loss.
	const std::string disabled_features = uam::cef::MacOsWebAppShortcutCrashDisabledFeatures();
	command_line->AppendSwitchWithValue("disable-features", disabled_features);

	// Skip first-run tasks and background-mode processes that may exercise
	// other macOS APIs removed or renamed in the beta OS.
	command_line->AppendSwitch("no-first-run");
	command_line->AppendSwitch("disable-background-mode");
	command_line->AppendSwitch("disable-background-networking");
	command_line->AppendSwitch("disable-component-update");
	command_line->AppendSwitch("disable-default-apps");
	command_line->AppendSwitch("disable-sync");

	if (process_type.empty())
	{
		uam::diagnostics::Write("[CEF] macOS web-app shortcut crash workaround: disable-features=" + disabled_features);
	}
#endif

	if (PlatformServicesFactory::Instance().process_service.EmbeddedBrowserUsesMockKeychain())
	{
		command_line->AppendSwitch("use-mock-keychain");
	}
}

void UamCefApp::OnRegisterCustomSchemes(CefRawPtr<CefSchemeRegistrar> registrar)
{
	uam::cef::RegisterUiScheme(registrar);
}

void UamCefApp::OnContextInitialized()
{
	CEF_REQUIRE_UI_THREAD();
	if (m_onManagementReady)
	{
		m_onManagementReady();
		return;
	}
	m_trustedUiIndexUrl = uam::cef::ResolveTrustedUiIndexUrl();
	CefRefPtr<CefValue> network_prediction = CefValue::Create();
	network_prediction->SetInt(uam::cef::kNetworkPredictionNever);
	CefString network_prediction_error;
	if (!CefRequestContext::GetGlobalContext()->SetPreference(uam::cef::kNetworkPredictionPreference, network_prediction, network_prediction_error))
	{
		uam::diagnostics::Write("[CEF] Could not disable network prediction: " + network_prediction_error.ToString());
	}
	CefString exe_dir_string;
	const std::filesystem::path exe_dir = CefGetPath(PK_DIR_EXE, exe_dir_string)
	                                          ? uam::paths::PathFromUtf8(exe_dir_string.ToString())
	                                          : std::filesystem::path(".");
	g_uiSchemeHandlerFactory = new UamUiSchemeHandlerFactory(uam::cef::ResolveTrustedUiRoot(exe_dir));
	if (!CefRegisterSchemeHandlerFactory("uam", "app", g_uiSchemeHandlerFactory))
	{
		FailStartup("Failed to register the bundled UAM UI scheme.");
		return;
	}

	// Reuse the pre-constructed client if Application already set it up
	// (e.g. with a BrowserReadyCallback).  Fall back to a fresh client if not.
	uam::AppState* app_state = uam_cef_globals::g_app_state;
	if (app_state == nullptr)
	{
		FailStartup("AppState is unavailable during context initialization.");
		return;
	}

	CefRefPtr<UamCefClient> client = uam_cef_globals::g_client;
	if (!client)
	{
		client = new UamCefClient(*app_state, m_trustedUiIndexUrl);
		uam_cef_globals::g_client = client;
	}

	CefBrowserSettings browser_settings;
	browser_settings.javascript = STATE_ENABLED;
	browser_settings.local_storage = STATE_ENABLED;
	browser_settings.javascript_access_clipboard = STATE_ENABLED;

	CefRect initial_bounds;
	initial_bounds.x = 100;
	initial_bounds.y = 100;
	initial_bounds.width = 1400;
	initial_bounds.height = 900;

	CefRefPtr<UamRootWindowDelegate> window_delegate = new UamRootWindowDelegate(initial_bounds);

	CefRefPtr<CefBrowserView> browser_view = CefBrowserView::CreateBrowserView(client, m_trustedUiIndexUrl, browser_settings, nullptr, nullptr, window_delegate);
	if (browser_view == nullptr)
	{
		FailStartup("Failed to create the application browser view.");
		return;
	}

	window_delegate->SetClient(client);
	client->SetNativeRecoveryCallback([window_delegate](bool visible) { window_delegate->ShowRecovery(visible); });
	window_delegate->SetBrowserView(browser_view);
	CefWindow::CreateTopLevelWindow(window_delegate);
}

void UamCefApp::OnBeforeChildProcessLaunch(CefRefPtr<CefCommandLine> /*command_line*/)
{
	// Called before each subprocess is launched (renderer, GPU, etc.)
	// No modifications needed for UAM.
}
