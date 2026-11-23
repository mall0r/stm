package cheevo

import (
	"bytes"
	"encoding/hex"
	"os/exec"
	"testing"
)

func TestEncodeBinaryVDFSimple(t *testing.T) {
	data := map[string]interface{}{
		"test": map[string]interface{}{
			"count": int32(42),
			"name":  "val",
		},
	}

	encoded, err := EncodeBinaryVDF(data)
	if err != nil {
		t.Fatalf("EncodeBinaryVDF failed: %v", err)
	}

	expectedHex := "00746573740002636f756e74002a000000016e616d650076616c000808"
	if hex.EncodeToString(encoded) != expectedHex {
		t.Errorf("got %s, expected %s", hex.EncodeToString(encoded), expectedHex)
	}
}

func TestInitialUserStatsStub(t *testing.T) {
	expectedHex := "006361636865000263726300000000000250656e64696e674368616e67657300000000000808"
	if hex.EncodeToString(InitialUserStatsStub) != expectedHex {
		t.Errorf("InitialUserStatsStub got %s, expected %s", hex.EncodeToString(InitialUserStatsStub), expectedHex)
	}
}

func TestEncodeBinaryVDFPythonInteroperability(t *testing.T) {
	// Verify python's vdf library can read back our binary encoding
	if _, err := exec.LookPath("python3"); err != nil {
		t.Skip("python3 not found, skipping interop test")
	}
	if err := exec.Command("python3", "-c", "import vdf").Run(); err != nil {
		t.Skip("python3 'vdf' module not installed, skipping interop test")
	}

	data := map[string]interface{}{
		"440": map[string]interface{}{
			"gamename": "Team Fortress 2",
			"version":  "1",
			"stats": map[string]interface{}{
				"1": map[string]interface{}{
					"id":   "1",
					"type": "4",
					"bits": map[string]interface{}{
						"0": map[string]interface{}{
							"bit":  int32(0),
							"name": "TF_TEST",
							"display": map[string]interface{}{
								"desc": map[string]interface{}{
									"english": "Test Description",
									"token":   "NEW_ACHIEVEMENT_1_0_DESC",
								},
								"hidden":    "0",
								"icon":      "icon.jpg",
								"icon_gray": "gray.jpg",
								"name": map[string]interface{}{
									"english": "Test Achievement",
									"token":   "NEW_ACHIEVEMENT_1_0_NAME",
								},
							},
						},
					},
				},
			},
		},
	}

	encoded, err := EncodeBinaryVDF(data)
	if err != nil {
		t.Fatalf("EncodeBinaryVDF failed: %v", err)
	}

	cmd := exec.Command("python3", "-c", `
import sys, vdf
data = sys.stdin.buffer.read()
loaded = vdf.binary_loads(data)
assert "440" in loaded
assert loaded["440"]["gamename"] == "Team Fortress 2"
assert loaded["440"]["stats"]["1"]["bits"]["0"]["name"] == "TF_TEST"
assert loaded["440"]["stats"]["1"]["bits"]["0"]["bit"] == 0
`)
	cmd.Stdin = bytes.NewReader(encoded)
	out, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatalf("python vdf.binary_loads failed on encoded output: %v, output: %s", err, string(out))
	}
}
