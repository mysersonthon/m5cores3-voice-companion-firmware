#include <cassert>
#include <cstdio>
#include <string>

#include "cores3_display.h"

namespace {

void TestTextSanitizer() {
    using cores3_text::SanitizeM5DisplayText;

    // Empty / whitespace preserved so bottom subtitle bar hides cleanly
    assert(SanitizeM5DisplayText("") == "");
    assert(SanitizeM5DisplayText("   \r\n  ") == "");

    // Normal Chinese text preserved
    assert(SanitizeM5DisplayText("你好，今天气温24度。") == "你好，今天气温24度。");

    // Fenced code blocks stripped completely
    const std::string mixed =
        "编译已完成。\n```cpp\nint main() { return 0; }\n```\n请查看结果！";
    const std::string clean_mixed = SanitizeM5DisplayText(mixed);
    assert(clean_mixed.find("```") == std::string::npos);
    assert(clean_mixed.find("int main") == std::string::npos);
    assert(clean_mixed.find("编译已完成") != std::string::npos);
    assert(clean_mixed.find("请查看结果") != std::string::npos);

    // Code-only payload collapses to safe placeholder instead of leaking code
    const std::string code_only =
        "```powershell\n$env:IDF_PATH='D:\\Espressif'\nInvoke-WebRequest http://x\n```";
    const std::string clean_code_only = SanitizeM5DisplayText(code_only);
    assert(clean_code_only.find("IDF_PATH") == std::string::npos);
    assert(clean_code_only.find("Invoke-WebRequest") == std::string::npos);
    assert(!clean_code_only.empty());

    // Multi-line shell / PowerShell commands without fences stripped
    const std::string shell =
        "请执行：\nPS> git status --short\nidf.py -B D:\\build build && echo done\n任务已结束。";
    const std::string clean_shell = SanitizeM5DisplayText(shell);
    assert(clean_shell.find("git status") == std::string::npos);
    assert(clean_shell.find("idf.py") == std::string::npos);
    assert(clean_shell.find("任务已结束") != std::string::npos);

    // Markdown clutter cleaned
    const std::string md = "## **标题**\n- 查看[文档](https://example.com)与 `M5CoreS3`\n| a | b |\n|---|---|";
    const std::string clean_md = SanitizeM5DisplayText(md);
    assert(clean_md.find("##") == std::string::npos);
    assert(clean_md.find("**") == std::string::npos);
    assert(clean_md.find("https://") == std::string::npos);
    assert(clean_md.find("文档") != std::string::npos);
    assert(clean_md.find("M5CoreS3") != std::string::npos);

    // UTF-8 safe truncation check
    std::string long_zh;
    for (int i = 0; i < 120; ++i) {
        long_zh += "中";
    }
    const std::string trunc = SanitizeM5DisplayText(long_zh, 60);
    assert(trunc.size() <= 60);
    assert(trunc.ends_with("..."));
    // Verify remaining prefix bytes are valid 3-byte UTF-8 multiples
    assert((trunc.size() - 3) % 3 == 0);
}

}  // namespace

int main() {
    TestTextSanitizer();
    std::printf("test_m5_text_sanitizer: ALL PASSED\n");
    return 0;
}
