//go:build !windows

package crafting

import maa "github.com/MaaXYZ/maa-framework-go/v4"

func focusGameWindowOnce(_ *maa.Controller) error {
	return nil
}

func waitGameWindowForeground(_ *maa.Controller, _ *maa.Tasker) bool {
	return true
}
