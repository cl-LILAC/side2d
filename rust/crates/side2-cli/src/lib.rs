//! `side2ctl` CLI, cold-start resilient MCP bridge, supervised updater, and
//! lean rescue console TUI.

pub mod ctl;
pub mod ipc_client;
pub mod mcp_bridge;
pub mod tui;
pub mod updater;

pub use ctl::run_ctl_main;
pub use tui::run_tui_main;
pub use updater::run_updater_main;
