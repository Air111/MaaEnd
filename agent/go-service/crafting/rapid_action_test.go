package crafting

import (
	"testing"

	maa "github.com/MaaXYZ/maa-framework-go/v4"
)

func TestRandomPointStaysInsideBox(t *testing.T) {
	box := maa.Rect{100, 200, 30, 20}
	for range 1000 {
		x, y, ok := randomPoint(box)
		if !ok {
			t.Fatal("randomPoint rejected a non-empty box")
		}
		if x < 100 || x >= 130 || y < 200 || y >= 220 {
			t.Fatalf("point (%d, %d) outside box %v", x, y, box)
		}
	}
}

func TestRandomPointRejectsEmptyBox(t *testing.T) {
	for _, box := range []maa.Rect{{10, 10, 0, 10}, {10, 10, 10, -1}} {
		if _, _, ok := randomPoint(box); ok {
			t.Fatalf("randomPoint accepted invalid box %v", box)
		}
	}
}
