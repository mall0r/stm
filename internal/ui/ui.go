package ui

import (
	"fmt"
	"strings"
)

// Catppuccin Mocha / Tokyo Night inspired ANSI color palette
const (
	Reset    = "\033[0m"
	Bold     = "\033[1m"
	Dim      = "\033[2m"
	Italic   = "\033[3m"

	Mauve    = "\033[38;5;141m"
	Pink     = "\033[38;5;212m"
	Sky      = "\033[38;5;117m"
	Cyan     = "\033[38;5;123m"
	Green    = "\033[38;5;120m"
	Yellow   = "\033[38;5;222m"
	Peach    = "\033[38;5;215m"
	Red      = "\033[38;5;203m"
	Lavender = "\033[38;5;189m"
	Muted    = "\033[38;5;244m"
	Subtext  = "\033[38;5;103m"
)

func PrintBanner(version string) {
	fmt.Printf("%s\n", Mauve)
	fmt.Println(`   ╭──────────────────────────────────────────────╮`)
	fmt.Printf(`   │   %s███████╗████████╗███╗   ███╗%s               │`+"\n", Sky, Mauve)
	fmt.Printf(`   │   %s██╔════╝╚══██╔══╝████╗ ████║%s   Steam Tool  │`+"\n", Sky, Mauve)
	fmt.Printf(`   │   %s███████╗   ██║   ██╔████╔██║%s   Manager     │`+"\n", Sky, Mauve)
	fmt.Printf(`   │   %s╚════██║   ██║   ██║╚██╔╝██║%s   v%-10s │`+"\n", Sky, Mauve, version)
	fmt.Printf(`   │   %s███████║   ██║   ██║ ╚═╝ ██║%s               │`+"\n", Sky, Mauve)
	fmt.Printf(`   │   %s╚══════╝   ╚═╝   ╚═╝     ╚═╝%s               │`+"\n", Sky, Mauve)
	fmt.Println(`   ╰──────────────────────────────────────────────╯`)
	fmt.Printf("%s   %sUnified SLSsteam • Lumen • LuaTools • CloudRedirect%s\n\n", Reset, Subtext, Reset)
}

func Header(title string) {
	fmt.Printf(" %s╭─ %s%s%s %s%s\n", Mauve, Bold, Cyan, title, Mauve, strings.Repeat("─", 54-len(title)))
}

func Footer() {
	fmt.Printf(" %s╰────────────────────────────────────────────────────────╯%s\n\n", Mauve, Reset)
}

func Row(label, value string) {
	fmt.Printf(" %s│%s  %-20s %s%s%s\n", Mauve, Reset, label, Bold, value, Reset)
}

func Pass(msg string) {
	fmt.Printf("  %s✔%s  %s\n", Green, Reset, msg)
}

func Warn(msg string) {
	fmt.Printf("  %s!%s  %s%s%s\n", Yellow, Reset, Yellow, msg, Reset)
}

func Fail(msg string) {
	fmt.Printf("  %s✖%s  %s%s%s\n", Red, Reset, Red, msg, Reset)
}

func Info(msg string) {
	fmt.Printf("  %s●%s  %s%s%s\n", Sky, Reset, Subtext, msg, Reset)
}

func Step(num, total int, msg string) {
	fmt.Printf("  %s[%d/%d]%s %s%s%s\n", Mauve, num, total, Reset, Bold, msg, Reset)
}
