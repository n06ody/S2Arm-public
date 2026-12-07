# 宿主别名表读者与会话回收，有 sanitizer 时另跑立即释放的负对照。
NATIVE_TEST_OWN += alias_rcu
.PHONY: native-test-alias_rcu native-test-alias_rcu-sanitizers
native-test-alias_rcu:
	CC="$(CC)" python3 graphics/nvn/tests/alias_rcu_sanitizer_test.py --out "$(BUILD)/tests/alias_rcu"

native-test-alias_rcu-sanitizers:
	CC="$(CC)" python3 graphics/nvn/tests/alias_rcu_sanitizer_test.py --out "$(BUILD)/tests/alias_rcu-san" --sanitizers

TEST_TARGETS += native-test-alias_rcu
