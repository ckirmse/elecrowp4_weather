#pragma once

// Network health monitor: periodically probes every layer of the network path
// (WiFi association, IP/DHCP, gateway ping, DNS, mDNS, C6 heartbeat, heap) and
// logs a compact one-line summary on healthy<->degraded transitions and at a
// slow steady-state cadence. Diagnostics only — it never takes recovery action.

// Creates the monitor task. Call after wifiManagerInit().
void netHealthInit();

// Feed the outcome of an application network operation (report upload, NTP
// sync) that ran while WiFi was connected. Safe to call from any task.
void netHealthReportResult(bool ok);
