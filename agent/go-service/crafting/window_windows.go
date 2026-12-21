//go:build windows

package crafting

import (
	"encoding/json"
	"fmt"
	"strings"
	"time"

	"github.com/MaaXYZ/MaaEnd/agent/go-service/pkg/pienv"
	maa "github.com/MaaXYZ/maa-framework-go/v4"
	"github.com/rs/zerolog/log"
	"golang.org/x/sys/windows"
)

const (
	win32FrontControllerName = "Win32-Front"

	win32SwRestore               = 9
	win32AttachThreadInputAttach = 1
	win32AttachThreadInputDetach = 0

	foregroundPollInterval = 100 * time.Millisecond
	focusRetryPollInterval = 20 * time.Millisecond
	focusRetryTimeout      = 200 * time.Millisecond
)

var (
	win32User32                       = windows.NewLazySystemDLL("user32.dll")
	win32Kernel32                     = windows.NewLazySystemDLL("kernel32.dll")
	win32ProcIsWindow                 = win32User32.NewProc("IsWindow")
	win32ProcShowWindow               = win32User32.NewProc("ShowWindow")
	win32ProcBringWindowToTop         = win32User32.NewProc("BringWindowToTop")
	win32ProcSetForegroundWindow      = win32User32.NewProc("SetForegroundWindow")
	win32ProcGetForegroundWindow      = win32User32.NewProc("GetForegroundWindow")
	win32ProcGetWindowThreadProcessID = win32User32.NewProc("GetWindowThreadProcessId")
	win32ProcAttachThreadInput        = win32User32.NewProc("AttachThreadInput")
	win32ProcGetCurrentThreadID       = win32Kernel32.NewProc("GetCurrentThreadId")
)

// focusGameWindowOnce 仅对 Win32-Front 将游戏窗口切到前台一次，不循环重试。
func focusGameWindowOnce(ctrl *maa.Controller) error {
	if pienv.ControllerName() != win32FrontControllerName {
		return nil
	}
	hwnd, err := controllerHWND(ctrl)
	if err != nil {
		return err
	}
	if !isWindowWin32(hwnd) {
		return fmt.Errorf("invalid game window hwnd: %#x", hwnd)
	}
	if foregroundWindowWin32() == hwnd {
		return nil
	}

	requestForegroundWindowWin32(hwnd)
	if waitForegroundWin32(hwnd, focusRetryTimeout) {
		return nil
	}
	focusWindowWithAttachedInputWin32(hwnd)
	if waitForegroundWin32(hwnd, focusRetryTimeout) {
		return nil
	}
	return fmt.Errorf("game window %#x did not come to the foreground", hwnd)
}

// waitGameWindowForeground 在 Win32-Front 失焦时阻塞等待，回到前台后继续；不会主动抢焦点。
func waitGameWindowForeground(ctrl *maa.Controller, tasker *maa.Tasker) bool {
	if pienv.ControllerName() != win32FrontControllerName {
		return true
	}
	hwnd, err := controllerHWND(ctrl)
	if err != nil {
		log.Error().Err(err).Str("component", componentName).Msg("failed to get game window handle")
		return false
	}

	paused := false
	for {
		if tasker.Stopping() {
			return false
		}
		if !isWindowWin32(hwnd) {
			log.Error().
				Str("component", componentName).
				Uint64("hwnd", uint64(hwnd)).
				Msg("game window no longer exists")
			return false
		}
		if foregroundWindowWin32() == hwnd {
			if paused {
				log.Info().Str("component", componentName).Msg("game window returned to foreground, resume rapid crafting")
			}
			return true
		}
		if !paused {
			log.Info().Str("component", componentName).Msg("game window lost foreground, pause rapid crafting")
			paused = true
		}
		time.Sleep(foregroundPollInterval)
	}
}

func controllerHWND(ctrl *maa.Controller) (uintptr, error) {
	if ctrl == nil {
		return 0, fmt.Errorf("nil controller")
	}
	infoStr, err := ctrl.GetInfo()
	if err != nil {
		return 0, fmt.Errorf("failed to get controller info: %w", err)
	}
	if strings.TrimSpace(infoStr) == "" {
		return 0, fmt.Errorf("empty controller info")
	}

	var info struct {
		Type string `json:"type"`
		HWnd uint64 `json:"hwnd"`
	}
	if err := json.Unmarshal([]byte(infoStr), &info); err != nil {
		return 0, fmt.Errorf("failed to parse controller info: %w", err)
	}
	if info.Type != "" && pienv.NormalizeControllerKind(info.Type) != pienv.ControllerKindWin32 {
		return 0, fmt.Errorf("controller type is %q, not win32", info.Type)
	}
	if info.HWnd == 0 {
		return 0, fmt.Errorf("controller info has no hwnd")
	}
	return uintptr(info.HWnd), nil
}

func requestForegroundWindowWin32(hwnd uintptr) {
	win32ProcShowWindow.Call(hwnd, win32SwRestore)
	win32ProcBringWindowToTop.Call(hwnd)
	win32ProcSetForegroundWindow.Call(hwnd)
}

func focusWindowWithAttachedInputWin32(hwnd uintptr) {
	currentThreadID := currentThreadIDWin32()
	targetThreadID := windowThreadIDWin32(hwnd)
	foregroundThreadID := windowThreadIDWin32(foregroundWindowWin32())

	detachForeground := attachThreadInputWin32(currentThreadID, foregroundThreadID)
	defer detachForeground()
	detachTarget := attachThreadInputWin32(currentThreadID, targetThreadID)
	defer detachTarget()

	requestForegroundWindowWin32(hwnd)
}

func attachThreadInputWin32(sourceThreadID, targetThreadID uintptr) func() {
	if sourceThreadID == 0 || targetThreadID == 0 || sourceThreadID == targetThreadID {
		return func() {}
	}
	ret, _, _ := win32ProcAttachThreadInput.Call(sourceThreadID, targetThreadID, win32AttachThreadInputAttach)
	if ret == 0 {
		return func() {}
	}
	return func() {
		win32ProcAttachThreadInput.Call(sourceThreadID, targetThreadID, win32AttachThreadInputDetach)
	}
}

func waitForegroundWin32(hwnd uintptr, timeout time.Duration) bool {
	deadline := time.Now().Add(timeout)
	for {
		if foregroundWindowWin32() == hwnd {
			return true
		}
		if time.Now().After(deadline) {
			return false
		}
		time.Sleep(focusRetryPollInterval)
	}
}

func isWindowWin32(hwnd uintptr) bool {
	ret, _, _ := win32ProcIsWindow.Call(hwnd)
	return ret != 0
}

func foregroundWindowWin32() uintptr {
	hwnd, _, _ := win32ProcGetForegroundWindow.Call()
	return hwnd
}

func windowThreadIDWin32(hwnd uintptr) uintptr {
	if hwnd == 0 {
		return 0
	}
	threadID, _, _ := win32ProcGetWindowThreadProcessID.Call(hwnd, 0)
	return threadID
}

func currentThreadIDWin32() uintptr {
	threadID, _, _ := win32ProcGetCurrentThreadID.Call()
	return threadID
}
