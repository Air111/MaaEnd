package crafting

import (
	"fmt"
	"math/rand/v2"
	"time"

	maa "github.com/MaaXYZ/maa-framework-go/v4"
	"github.com/rs/zerolog/log"
)

const (
	componentName = "CraftingRapidAction"
	// materialInsufficientNode 是 Crafting.json 中识别“当前材料不足”的节点。
	materialInsufficientNode = "CraftingTaskMaterialInsufficient"

	// clickInterval 是两次点击之间的目标间隔（约 0.2s/次）。
	clickInterval    = 200 * time.Millisecond
	stopPollInterval = 20 * time.Millisecond
)

// CraftingRapidAction 循环点击简易制作页右下角制作按钮，直到识别到材料不足。
// 动作由 Pipeline 在确认简易制作页和制作按钮后调用，按钮区域由 arg.Box 给出；
// 制作成功页不单独识别，下一次点击同一区域即可将其关闭。
type CraftingRapidAction struct{}

var _ maa.CustomActionRunner = (*CraftingRapidAction)(nil)

// Run implements maa.CustomActionRunner.
func (a *CraftingRapidAction) Run(ctx *maa.Context, arg *maa.CustomActionArg) bool {
	if ctx == nil || arg == nil {
		log.Error().Str("component", componentName).Msg("nil context or action arg")
		return false
	}
	tasker := ctx.GetTasker()
	if tasker == nil {
		log.Error().Str("component", componentName).Msg("nil tasker")
		return false
	}
	ctrl := tasker.GetController()
	if ctrl == nil {
		log.Error().Str("component", componentName).Msg("nil controller")
		return false
	}

	box := arg.Box
	if box.Width() <= 0 || box.Height() <= 0 {
		log.Error().
			Str("component", componentName).
			Int("width", box.Width()).
			Int("height", box.Height()).
			Msg("invalid click box")
		return false
	}

	// 只在启动时把游戏窗口切到前台一次；运行中失焦只暂停点击，不重复抢焦点。
	if err := focusGameWindowOnce(ctrl); err != nil {
		log.Warn().
			Err(err).
			Str("component", componentName).
			Msg("failed to focus game window once, clicks will wait for foreground")
	}

	start := time.Now()
	var lastClick time.Time
	clicks := 0

	for {
		if tasker.Stopping() {
			log.Info().Str("component", componentName).Int("clicks", clicks).Msg("task stopping, exit rapid crafting")
			return true
		}
		if !waitGameWindowForeground(ctrl, tasker) {
			if tasker.Stopping() {
				log.Info().Str("component", componentName).Int("clicks", clicks).Msg("task stopping while waiting for foreground")
				return true
			}
			log.Error().Str("component", componentName).Msg("game window unavailable, exit rapid crafting")
			return false
		}

		insufficient, err := isMaterialInsufficient(ctx, ctrl)
		if err != nil {
			log.Error().Err(err).Str("component", componentName).Msg("failed to check material state")
			return false
		}
		if insufficient {
			log.Info().
				Str("component", componentName).
				Int("clicks", clicks).
				Dur("elapsed", time.Since(start)).
				Msg("materials insufficient, rapid crafting finished")
			return true
		}

		if !lastClick.IsZero() {
			if !sleepInterruptible(tasker, clickInterval-time.Since(lastClick)) {
				log.Info().Str("component", componentName).Int("clicks", clicks).Msg("task stopping while pacing clicks")
				return true
			}
		}

		// 识别和等待期间都可能失焦，点击前再确认一次前台状态。
		if !waitGameWindowForeground(ctrl, tasker) {
			if tasker.Stopping() {
				return true
			}
			log.Error().Str("component", componentName).Msg("game window unavailable before click")
			return false
		}

		x, y, ok := randomPoint(box)
		if !ok {
			log.Error().Str("component", componentName).Msg("failed to pick a random click point")
			return false
		}
		job, err := ctrl.PostClick(x, y)
		if err != nil {
			log.Error().Err(err).Str("component", componentName).Int("x", int(x)).Int("y", int(y)).Msg("click failed")
			return false
		}
		job.Wait()
		if err := job.Error(); err != nil {
			log.Error().Err(err).Str("component", componentName).Int("x", int(x)).Int("y", int(y)).Msg("click failed")
			return false
		}
		if !job.Success() {
			log.Error().Str("component", componentName).Int("x", int(x)).Int("y", int(y)).Msg("click job failed")
			return false
		}

		lastClick = time.Now()
		clicks++
		log.Debug().
			Str("component", componentName).
			Int("x", int(x)).
			Int("y", int(y)).
			Int("clicks", clicks).
			Msg("rapid crafting click")
	}
}

func isMaterialInsufficient(ctx *maa.Context, ctrl *maa.Controller) (bool, error) {
	job, err := ctrl.PostScreencap()
	if err != nil {
		return false, err
	}
	job.Wait()
	if err := job.Error(); err != nil {
		return false, err
	}
	if !job.Success() {
		return false, fmt.Errorf("screencap failed")
	}
	img, err := ctrl.CacheImage()
	if err != nil {
		return false, err
	}
	if img == nil {
		return false, fmt.Errorf("cached screenshot is nil")
	}
	detail, err := ctx.RunRecognition(materialInsufficientNode, img)
	if err != nil {
		return false, err
	}
	return detail != nil && detail.Hit, nil
}

func randomPoint(box maa.Rect) (int32, int32, bool) {
	width, height := box.Width(), box.Height()
	if width <= 0 || height <= 0 {
		return 0, 0, false
	}
	x := box.X() + rand.IntN(width)
	y := box.Y() + rand.IntN(height)
	return int32(x), int32(y), true
}

func sleepInterruptible(tasker *maa.Tasker, duration time.Duration) bool {
	if duration <= 0 {
		return !tasker.Stopping()
	}
	deadline := time.Now().Add(duration)
	for {
		if tasker.Stopping() {
			return false
		}
		remaining := time.Until(deadline)
		if remaining <= 0 {
			return true
		}
		time.Sleep(min(remaining, stopPollInterval))
	}
}
