package credits

import (
	"fmt"
	"stm/internal/ui"
)

type CreditItem struct {
	Name        string
	Role        string
	URL         string
	Description string
}

var UpstreamAuthors = []CreditItem{
	{
		Name:        "Swwapys",
		Role:        "Creator & Core Engine Architect",
		URL:         "https://github.com/swwayps",
		Description: "Creator of SLSsteam, Lumen, CloudRedirect, and LuaTools.",
	},
	{
		Name:        "niwia",
		Role:        "Creator of SLS-AH (SLSah)",
		URL:         "https://github.com/niwia/SLSah",
		Description: "Pioneered Steam achievement schema extraction algorithms and Binary VDF encoding.",
	},
	{
		Name:        "Rafie-kun",
		Role:        "Upstream Maintainer & Contributor",
		URL:         "https://github.com/Rafie-kun",
		Description: "Upstream maintenance and continuous community contributions.",
	},
}

var EcosystemProjects = []CreditItem{
	{
		Name:        "GreenVapor Linux",
		Role:        "Proton Subsystem & Linux Ecosystem Research",
		URL:         "https://github.com/vaporgreen/greenvapor-linux",
		Description: "Pioneered research into Proton proxy DLL overrides (WINEDLLOVERRIDES) and Unreal Engine 4/5 shipping executable redirection.",
	},
}

var CommunityTesters = []string{
	"@orbit",
	"@lele",
	"@re_no_one",
	"@water",
	"@nightmare",
}

// PrintCredits outputs the full styled credits block to stdout
func PrintCredits() {
	ui.Header("Upstream Authors & Community Credits")

	fmt.Printf("   %sUpstream Creators & Core Components:%s\n", ui.Bold, ui.Reset)
	for _, a := range UpstreamAuthors {
		fmt.Printf("    • %s%-12s%s %s(%s)%s\n      %s%s%s\n",
			ui.Cyan, a.Name, ui.Reset, ui.Subtext, a.Role, ui.Reset,
			ui.Muted, a.Description, ui.Reset)
	}
	fmt.Println()

	fmt.Printf("   %sResearch & Linux Gaming Ecosystem:%s\n", ui.Bold, ui.Reset)
	for _, p := range EcosystemProjects {
		fmt.Printf("    • %s%-18s%s %s<%s>%s\n      %s%s%s\n",
			ui.Green, p.Name, ui.Reset, ui.Subtext, p.URL, ui.Reset,
			ui.Muted, p.Description, ui.Reset)
	}
	fmt.Println()

	fmt.Printf("   %sCommunity Testers Roll of Honor:%s\n", ui.Bold, ui.Reset)
	fmt.Printf("    %sSpecial thanks to the dedicated testers who helped test and verify stm:%s\n    ", ui.Subtext, ui.Reset)
	for i, tester := range CommunityTesters {
		if i > 0 {
			fmt.Printf("  %s•%s  ", ui.Subtext, ui.Reset)
		}
		fmt.Printf("%s%s%s", ui.Mauve, tester, ui.Reset)
	}
	fmt.Printf("\n\n")

	ui.Footer()
}

// CreditsText returns plain text formatted credits for inclusion in reports or release notes
func CreditsText() string {
	res := "==============================================================================\n"
	res += "  Upstream Authors & Community Credits\n"
	res += "==============================================================================\n\n"

	res += "[Upstream Creators & Core Components]\n"
	for _, a := range UpstreamAuthors {
		res += fmt.Sprintf(" - %s (%s): %s [%s]\n", a.Name, a.Role, a.Description, a.URL)
	}
	res += "\n[Research & Linux Ecosystem]\n"
	for _, p := range EcosystemProjects {
		res += fmt.Sprintf(" - %s: %s [%s]\n", p.Name, p.Description, p.URL)
	}
	res += "\n[Community Testers Roll of Honor]\n"
	for _, t := range CommunityTesters {
		res += fmt.Sprintf(" - %s\n", t)
	}
	return res
}
