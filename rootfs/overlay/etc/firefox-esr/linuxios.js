// iOS lets no program generate machine code: use the interpreters. The
// "baseline interpreter" is generated code too.
pref("javascript.options.main_process_disable_jit", true);
pref("javascript.options.blinterp", false);
pref("javascript.options.baselinejit", false);
pref("javascript.options.ion", false);
pref("javascript.options.native_regexp", false);
pref("javascript.options.wasm", false);
pref("javascript.options.asmjs", false);
pref("gfx.webrender.software", true);
pref("media.gmp-manager.updateEnabled", false);
// All processes share the memory allowance of one iOS app.
pref("fission.autostart", false);
pref("dom.ipc.processCount", 1);
pref("dom.ipc.processPrelaunch.enabled", false);
pref("browser.sessionstore.max_tabs_undo", 5);
pref("browser.shell.checkDefaultBrowser", false);
pref("datareporting.policy.dataSubmissionEnabled", false);
pref("browser.aboutwelcome.enabled", false);
// The fork server clones processes without exec, which leaves them interpreted.
pref("dom.ipc.forkserver.enable", false);
pref("network.process.enabled", false);
pref("media.rdd-process.enabled", false);
pref("media.utility-process.enabled", false);
pref("extensions.webextensions.remote", false);
pref("browser.tabs.remote.separatePrivilegedContentProcess", false);
pref("browser.tabs.remote.separatePrivilegedMozillaWebContentProcess", false);
pref("security.sandbox.content.level", 0);
