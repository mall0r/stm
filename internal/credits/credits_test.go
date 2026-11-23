package credits

import (
	"strings"
	"testing"
)

func TestCreditsData(t *testing.T) {
	if len(UpstreamAuthors) == 0 {
		t.Fatal("expected UpstreamAuthors to be populated")
	}
	if len(EcosystemProjects) == 0 {
		t.Fatal("expected EcosystemProjects to be populated")
	}
	if len(CommunityTesters) < 5 {
		t.Fatalf("expected at least 5 testers, got %d", len(CommunityTesters))
	}

	foundOrbit := false
	for _, tester := range CommunityTesters {
		if tester == "@orbit" {
			foundOrbit = true
			break
		}
	}
	if !foundOrbit {
		t.Errorf("expected @orbit in CommunityTesters")
	}

	text := CreditsText()
	if !strings.Contains(text, "Swwapys") {
		t.Errorf("expected CreditsText to contain Swwapys")
	}
	if !strings.Contains(text, "GreenVapor") {
		t.Errorf("expected CreditsText to contain GreenVapor")
	}
	if !strings.Contains(text, "@nightmare") {
		t.Errorf("expected CreditsText to contain @nightmare")
	}
}

func TestPrintCreditsRuns(t *testing.T) {
	// Ensure PrintCredits does not panic
	PrintCredits()
}
