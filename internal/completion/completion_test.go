package completion

import (
	"strings"
	"testing"
)

func TestCompletions(t *testing.T) {
	bash := GenBashCompletion()
	if !strings.Contains(bash, "_stm_completions()") {
		t.Errorf("bash completion missing entrypoint function")
	}
	if !strings.Contains(bash, "complete -F _stm_completions stm") {
		t.Errorf("bash completion missing complete registration")
	}

	zsh := GenZshCompletion()
	if !strings.Contains(zsh, "#compdef stm") {
		t.Errorf("zsh completion missing #compdef header")
	}
	if !strings.Contains(zsh, "_stm()") {
		t.Errorf("zsh completion missing _stm entrypoint")
	}

	fish := GenFishCompletion()
	if !strings.Contains(fish, "complete -c stm") {
		t.Errorf("fish completion missing complete -c stm")
	}
}
