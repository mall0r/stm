// Catppuccin Mocha / Tokyo Night inspired ANSI color palette
pub const RESET: &str = "\x1b[0m";
pub const BOLD: &str = "\x1b[1m";
#[allow(dead_code)]
pub const DIM: &str = "\x1b[2m";
#[allow(dead_code)]
pub const ITALIC: &str = "\x1b[3m";

pub const MAUVE: &str = "\x1b[38;5;141m";
#[allow(dead_code)]
pub const PINK: &str = "\x1b[38;5;212m";
pub const SKY: &str = "\x1b[38;5;117m";
pub const CYAN: &str = "\x1b[38;5;123m";
pub const GREEN: &str = "\x1b[38;5;120m";
pub const YELLOW: &str = "\x1b[38;5;222m";
#[allow(dead_code)]
pub const PEACH: &str = "\x1b[38;5;215m";
pub const RED: &str = "\x1b[38;5;203m";
#[allow(dead_code)]
pub const LAVENDER: &str = "\x1b[38;5;189m";
pub const MUTED: &str = "\x1b[38;5;244m";
pub const SUBTEXT: &str = "\x1b[38;5;103m";

pub fn print_banner(version: &str) {
    println!("{MAUVE}");
    println!("   ╭──────────────────────────────────────────────╮");
    println!("   │   {SKY}███████╗████████╗███╗   ███╗{MAUVE}               │");
    println!("   │   {SKY}██╔════╝╚══██╔══╝████╗ ████║{MAUVE}   Steam Tool  │");
    println!("   │   {SKY}███████╗   ██║   ██╔████╔██║{MAUVE}   Manager     │");
    println!("   │   {SKY}╚════██║   ██║   ██║╚██╔╝██║{MAUVE}   v{version:<10} │");
    println!("   │   {SKY}███████║   ██║   ██║ ╚═╝ ██║{MAUVE}               │");
    println!("   │   {SKY}╚══════╝   ╚═╝   ╚═╝     ╚═╝{MAUVE}               │");
    println!("   ╰──────────────────────────────────────────────╯");
    println!("{RESET}   {SUBTEXT}Unified SLSsteam • Lumen • LuaTools • CloudRedirect{RESET}\n");
}

pub fn header(title: &str) {
    let pad = 54usize.saturating_sub(title.len());
    println!(
        " {MAUVE}╭─ {BOLD}{CYAN}{title}{MAUVE} {}",
        "─".repeat(pad)
    );
}

pub fn footer() {
    println!(" {MAUVE}╰────────────────────────────────────────────────────────╯{RESET}\n");
}

pub fn row(label: &str, value: &str) {
    println!(" {MAUVE}│{RESET}  {label:<20} {BOLD}{value}{RESET}");
}

pub fn pass(msg: &str) {
    println!("  {GREEN}✔{RESET}  {msg}");
}

pub fn warn(msg: &str) {
    println!("  {YELLOW}!{RESET}  {YELLOW}{msg}{RESET}");
}

pub fn fail(msg: &str) {
    println!("  {RED}✖{RESET}  {RED}{msg}{RESET}");
}

pub fn info(msg: &str) {
    println!("  {SKY}●{RESET}  {SUBTEXT}{msg}{RESET}");
}

pub fn step(num: usize, total: usize, msg: &str) {
    println!("  {MAUVE}[{num}/{total}]{RESET} {BOLD}{msg}{RESET}");
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ui_functions_do_not_panic_on_long_titles() {
        header("Short");
        header(&"A".repeat(80));
        row("Key", "Value");
        pass("ok");
        warn("warn");
        fail("fail");
        info("info");
        step(1, 5, "step");
        footer();
        print_banner("2.0.0");
    }
}
