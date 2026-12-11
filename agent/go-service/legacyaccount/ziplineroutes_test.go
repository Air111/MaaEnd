package legacyaccount

import (
	"encoding/json"
	"os"
	"path/filepath"
	"testing"
)

func writeRoutesFile(t *testing.T, dir, content string) {
	t.Helper()
	if err := os.WriteFile(filepath.Join(dir, "ZiplineRoutes.json"), []byte(content), 0644); err != nil {
		t.Fatalf("write ZiplineRoutes.json: %v", err)
	}
}

func readRoutesFile(t *testing.T, dir string) map[string]any {
	t.Helper()
	data, err := os.ReadFile(filepath.Join(dir, "ZiplineRoutes.json"))
	if err != nil {
		t.Fatalf("read ZiplineRoutes.json: %v", err)
	}
	var fields map[string]any
	if err := json.Unmarshal(data, &fields); err != nil {
		t.Fatalf("parse ZiplineRoutes.json: %v", err)
	}
	return fields
}

func TestMigrateZiplineRoutesOnlyRenamesAccount(t *testing.T) {
	dir := t.TempDir()
	writeRoutesFile(t, dir, `{
    "version": 1,
    "updated_at": "2026-11-18T03:15:52Z",
    "routes": [
        {
            "account_id": "525a18534cc0596a",
            "zone_name": "map02base",
            "goal": [1083.307, 1455.27],
            "goal_deck_y": 90.5,
            "towers": [{"level_id": "map02_lv001", "x": 0, "y": 0, "z": 0}]
        },
        {
            "account_id": "c9a3f2d0d92bc87e",
            "zone_name": "map01base",
            "goal": [1132.831, 900.497],
            "towers": [{"level_id": "map01_lv005", "x": 0, "y": 0, "z": 0}]
        },
        {
            "account_id": "",
            "zone_name": "map01base",
            "goal": [500, 600],
            "towers": [{"level_id": "map01_lv005", "x": 0, "y": 0, "z": 0}]
        }
    ]
}`)

	if err := migrateZiplineRoutes(dir, "525a18534cc0596a", "129xxx3636"); err != nil {
		t.Fatalf("migrate: %v", err)
	}

	fields := readRoutesFile(t, dir)
	if version, _ := fields["version"].(float64); version != 1 {
		t.Errorf("version changed to %v, want 1 (goal shift is done by the reader)", fields["version"])
	}
	routes, _ := fields["routes"].([]any)
	if len(routes) != 3 {
		t.Fatalf("routes count = %d, want 3", len(routes))
	}
	first, _ := routes[0].(map[string]any)
	if got := first["account_id"]; got != "129xxx3636" {
		t.Errorf("first account_id = %v, want 129xxx3636", got)
	}
	if goal, _ := first["goal"].([]any); len(goal) != 2 || goal[0].(float64) != 1083.307 {
		t.Errorf("goal changed: %v", first["goal"])
	}
	second, _ := routes[1].(map[string]any)
	if got := second["account_id"]; got != "c9a3f2d0d92bc87e" {
		t.Errorf("other account must stay legacy, got %v", got)
	}
	third, _ := routes[2].(map[string]any)
	if got := third["account_id"]; got != "" {
		t.Errorf("unowned route account_id = %v, want empty", got)
	}
}

func TestMigrateZiplineRoutesIdempotent(t *testing.T) {
	dir := t.TempDir()
	writeRoutesFile(t, dir, `{"version": 1, "routes": [{"account_id": "525a18534cc0596a", "zone_name": "map02base", "goal": [1, 2]}]}`)

	if err := migrateZiplineRoutes(dir, "525a18534cc0596a", "129xxx3636"); err != nil {
		t.Fatalf("first migrate: %v", err)
	}
	before, err := os.ReadFile(filepath.Join(dir, "ZiplineRoutes.json"))
	if err != nil {
		t.Fatalf("read after first migrate: %v", err)
	}
	if err := migrateZiplineRoutes(dir, "525a18534cc0596a", "129xxx3636"); err != nil {
		t.Fatalf("second migrate: %v", err)
	}
	after, err := os.ReadFile(filepath.Join(dir, "ZiplineRoutes.json"))
	if err != nil {
		t.Fatalf("read after second migrate: %v", err)
	}
	if string(before) != string(after) {
		t.Errorf("second migrate rewrote the file")
	}
}

func TestHasLegacyZiplineRoutes(t *testing.T) {
	dir := t.TempDir()
	writeRoutesFile(t, dir, `{"version": 1, "routes": [{"account_id": "525a18534cc0596a", "zone_name": "map02base", "goal": [1, 2]}]}`)

	has, err := hasLegacyZiplineRoutes(dir)
	if err != nil || !has {
		t.Fatalf("hasLegacy = %v, err = %v, want true", has, err)
	}
	if err := migrateZiplineRoutes(dir, "525a18534cc0596a", "129xxx3636"); err != nil {
		t.Fatalf("migrate: %v", err)
	}
	has, err = hasLegacyZiplineRoutes(dir)
	if err != nil || has {
		t.Fatalf("hasLegacy after migration = %v, err = %v, want false", has, err)
	}
}

func TestMigrateZiplineRoutesMissingFile(t *testing.T) {
	if err := migrateZiplineRoutes(t.TempDir(), "525a18534cc0596a", "129xxx3636"); err != nil {
		t.Fatalf("missing file must be a no-op, got %v", err)
	}
}
