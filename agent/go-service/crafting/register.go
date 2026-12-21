package crafting

import maa "github.com/MaaXYZ/maa-framework-go/v4"

// Register registers the crafting custom actions.
func Register() {
	maa.AgentServerRegisterCustomAction("CraftingRapidAction", &CraftingRapidAction{})
}
