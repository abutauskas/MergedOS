// SPDX-License-Identifier: BSD-2-Clause
// Default preferences for Firefox on MergedOS (packed by tools/firefox_pack.py).

// No GPU: software WebRender in the parent process.
pref("gfx.webrender.software", true);
pref("layers.acceleration.disabled", true);
pref("layers.gpu-process.enabled", false);
pref("webgl.disabled", true);
pref("media.hardware-video-decoding.enabled", false);

// As few processes as possible: every one costs memory.
pref("fission.autostart", false);
pref("dom.ipc.processCount", 1);
pref("dom.ipc.processCount.webIsolated", 1);
pref("dom.ipc.processPrelaunch.enabled", false);
pref("media.rdd-process.enabled", false);
pref("media.utility-process.enabled", false);
pref("network.process.enabled", false);
pref("browser.tabs.unloadOnLowMemory", true);

// No first-run pages or dialogs.
pref("browser.aboutwelcome.enabled", false);
pref("browser.shell.checkDefaultBrowser", false);
pref("browser.startup.homepage_override.mstone", "ignore");
pref("termsofuse.bypassNotification", true);
pref("datareporting.policy.dataSubmissionPolicyBypassNotification", true);
pref("browser.startup.page", 1);
pref("browser.startup.homepage", "about:blank");
pref("browser.newtabpage.enabled", false);

// No background traffic: nothing but what the user asks for.
pref("app.update.disabledForTesting", true);
pref("datareporting.policy.dataSubmissionEnabled", false);
pref("datareporting.healthreport.uploadEnabled", false);
pref("toolkit.telemetry.enabled", false);
pref("app.normandy.enabled", false);
pref("app.shield.optoutstudies.enabled", false);
pref("network.captive-portal-service.enabled", false);
pref("network.connectivity-service.enabled", false);
pref("network.prefetch-next", false);
pref("network.dns.disablePrefetch", true);
pref("network.http.speculative-parallel-limit", 0);
pref("browser.safebrowsing.malware.enabled", false);
pref("browser.safebrowsing.phishing.enabled", false);
pref("browser.safebrowsing.downloads.enabled", false);
pref("extensions.update.enabled", false);
pref("extensions.getAddons.cache.enabled", false);
pref("services.settings.server", "data:,#remote-settings-dummy/v1");
pref("browser.search.update", false);
pref("browser.urlbar.suggest.searches", false);
pref("geo.enabled", false);
pref("dom.push.connection.enabled", false);
pref("browser.region.update.enabled", false);
pref("browser.region.network.url", "");
pref("media.gmp-manager.updateEnabled", false);
pref("network.trr.mode", 5);
pref("security.OCSP.enabled", 0);
