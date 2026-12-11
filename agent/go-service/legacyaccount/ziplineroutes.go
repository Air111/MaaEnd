package legacyaccount

import "path/filepath"

// ZiplineRoutes.json 由 cpp-algo 与滑索编辑器共同读写，routes[] 每条以
// (account_id, zone_name, goal) 区分；account_id 为空表示不限账号。

func ziplineRoutesPath(dir string) string { return filepath.Join(dir, "ZiplineRoutes.json") }

// migrateZiplineRoutes 把旧标识的手工滑索路径改到掩码名下。
//
// 只改 account_id，不动 version 与 goal：goal 的 1.7.2 原点平移由读取方按 version 处理
// （cpp-algo ZiplineRoutes::load / 编辑器 load_saved_routes），这里提前平移会让读取方
// 再平移一次。account_id 为空的条目保持不限账号。
func migrateZiplineRoutes(dir, legacyID, accountID string) error {
	path := ziplineRoutesPath(dir)
	fields, err := readObject(path)
	if err != nil || fields == nil {
		return err
	}
	routes := readObjectArray(fields, "routes")
	changed := false
	for _, route := range routes {
		if stringField(route, "account_id") == legacyID {
			setField(route, "account_id", accountID)
			changed = true
		}
	}
	if !changed {
		return nil
	}
	setField(fields, "routes", routes)
	return writeObject(path, fields)
}

func hasLegacyZiplineRoutes(dir string) (bool, error) {
	fields, err := readObject(ziplineRoutesPath(dir))
	if err != nil || fields == nil {
		return false, err
	}
	for _, route := range readObjectArray(fields, "routes") {
		if isLegacyID(stringField(route, "account_id")) {
			return true, nil
		}
	}
	return false, nil
}
