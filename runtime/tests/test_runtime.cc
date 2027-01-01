// SPDX-License-Identifier: GPL-3.0-only
#include "songyan_asr.h"
#include "../src/english_numerals.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

static bool check_dictation_numbers() {
  const struct { const char* spoken; const char* expected; } cases[] = {
      {"上午八点三十分开会", "上午8点30分开会"},
      {"三点十五分出发", "3点15分出发"},
      {"下午四点二十五到", "下午4点25到"},
      {"明天上午十点一刻", "明天上午10点一刻"},
      {"凌晨零点零五分", "凌晨0点05分"},
      {"四点半出门", "4点半出门"},
      {"两三天就到了", "两三天就到了"},
      {"我想要两三个人", "我想要两三个人"},
      {"八九十块钱", "八九十块钱"},
      {"五六百元就行", "五六百元就行"},
      {"还要十一二天", "还要十一二天"},
      {"大约百分之三五", "大约百分之三五"},
      {"两千零六十元", "2060元"},
      {"一百二十个", "120个"},
      {"三点一四一五", "3.1415"},
      {"温度下降了三点二度", "温度下降了3.2度"},
      {"增加百分之二十五点六", "增加25.6%"},
      {"二零二六年五月三号", "2026年5月3号"},
      {"一点一滴", "一点一滴"},
      {"我十分感谢你", "我十分感谢你"},
      {"等我十分钟", "等我10分钟"},
      {"下午三点二十分", "下午3点20分"},
      {"千万别忘了", "千万别忘了"},
      {"用百度搜一下", "用百度搜一下"},
      {"涨了两个百分点", "涨了两个百分点"},
      {"花了几百块", "花了几百块"},
      {"来了几十个人", "来了几十个人"},
      {"来了上千人", "来了上千人"},
      {"只有十分之一", "只有十分之一"},
      {"不到二十分之一", "不到二十分之一"},
      {"一共三百块", "一共300块"},
      {"晚上三百人", "晚上300人"},
  };
  bool ok = true;
  for (const auto& c : cases) {
    char text[256]{};
    syasr_postproc_apply(nullptr, nullptr, c.spoken, text, sizeof(text));
    if (std::string_view(text) != c.expected) {
      std::fprintf(stderr, "FAIL: %s -> %s, expected %s\n", c.spoken, text, c.expected);
      ok = false;
    }
  }
  return ok;
}

static bool check_english_numbers() {
  const auto check = [](std::string text, std::string_view expected) {
    const std::string raw = text;
    songyan::mobile::english_numbers::format(text);
    if (text == expected) return true;
    std::fprintf(stderr, "FAIL: %s -> %s\n", raw.c_str(), text.c_str());
    return false;
  };
  bool ok = check("minus three point zero five percent", "-3.05%") &
            check("twenty-five basis points in twenty twenty four", "25 basis points in 2024") &
            check("it is plus three degrees", "it is +3 degrees") &
            check("two hundred to three hundred dollars", "200 to $300");
  // An ordinal, the start of a range, a word that is also a sign, and a duration.
  for (const auto* raw : {"the one hundred fiftieth anniversary", "one hundred and twenty first street",
                          "two to three hundred dollars", "two or three thousand people",
                          "between two and three million dollars", "milk plus two eggs",
                          "I am positive one of them left", "for twenty fifteen minute sessions"})
    ok &= check(raw, raw);
  return ok;
}

// The app opens whatever file the user picked. Deep nesting must fail, not crash.
static bool check_nested_index(const char* path) {
  std::ifstream in(path, std::ios::binary);
  std::string data(std::istreambuf_iterator<char>(in), {});
  constexpr size_t header_end = 4 + 8 * 4 + 2 * 4 + 4 * 8;
  if (data.size() < header_end) return false;
  const uint64_t index[] = {data.size(), 1000005};
  std::memcpy(data.data() + header_end - sizeof(index), index, sizeof(index));
  data += "{\"a\":" + std::string(1000000, '[');
  const auto copy = std::filesystem::temp_directory_path() / "songyan-nested.sypost";
  std::ofstream(copy, std::ios::binary) << data;
  char err[256]{};
  auto* editor = syasr_postproc_open(copy.c_str(), err, sizeof(err));
  std::filesystem::remove(copy);
  if (!editor) return true;
  syasr_postproc_close(editor);
  std::fprintf(stderr, "FAIL: a nested index was accepted\n");
  return false;
}

static bool check_standalone_editor(const char* path) {
  char err[256]{};
  auto* editor = syasr_postproc_open(path, err, sizeof(err));
  if (!editor) {
    std::fprintf(stderr, "FAIL: syasr_postproc_open: %s\n", err);
    return false;
  }
  const struct { const char* spoken; const char* required; const char* forbidden = nullptr; } cases[] = {
      {"Do you know the shortcut for that?", "you know"},
      {"你说 you know 是什么意思", "you know"},
      {"She is basically correct", "basically"},
      {"点那个 OK 按钮", "那个"},
      {"请你不要删除刚才的那个 PDF", "那个"},
      {"我在项目里提了个 pr能麻烦你 review 一下吗", "能麻烦你 review 一下吗？"},
      {"麻烦你把我刚才说的那个 issue发给大家就可以了不用再单独给我发一份", "issue发给大家"},
      {"我给你发了个新的 issue能麻烦你看看吗", "能麻烦你"},
      {"我在你的项目里面发了个消息可以麻烦你看一下吗", "可以麻烦你"},
      {"我们先这样吧明天再聊", "吧，明天"},
      {"我明天不在公司你能帮我签收吗", "公司，你能"},
      {"我们已经回家了你还在公司吗", "回家了。你还在公司吗？"},
      {"你到了吗我在这里等你", "吗？我"},
      {"今天我们先到这儿明天见", "明天见。"},
      {"我们已经到了，先去吃饭。你等会来吗？", "吃饭。你等会来吗？"},
      {"在 Code Editor 里面输入 user username", "user username"},
      {"good呃morning", "good morning"},
      {"你打开 project呃settings", "project settings"},
      {"try that嗯again", "that again"},
      {"the price is 20呃30 dollars", "20 30", "2030"},
      {"电话 13812345678", "电话 13812345678", "."},
      {"电话 138 1234 5678", "电话 138 1234 5678", "."},
      {"订单编号为123456", "订单编号为123456", "."},
      {"order ID AB125", "order ID AB125", "."},
      {"合同编号 123-456-789。", "合同编号 123-456-789。"},
      {"order ID AB125.", "order ID AB125."},
      {"do not呃send", "not send"},
      {"hello,呃there", "hello, there"},
      {"open uh settings", "open settings", "open  settings"},
      {"this test tests whether it works", "test tests"},
      {"他帮我我帮他", "他帮我我帮他"},
      {"你告诉我我会怎么做", "告诉我我会"},
      {"我们一直在研究研究生就业问题", "研究研究生"},
      {"我不能不能这样", "不能不能"},
      {"Do not not turn it on", "not not"},
      {"I know that that was the only way", "that that"},
      {"I can can peaches", "can can"},
      {"No no no, stop", "No no no"},
      {"Send it to Nancy, sorry she is not here", "Nancy"},
      {"Send it to Nancy actually she is not here", "Nancy"},
      {"Please send the report to Sarah, sorry, I never finished it", "Sarah"},
      {"Please send the report to Sarah, sorry, to be clear she hasn't seen it", "Sarah"},
      {"Send it to Alex, I mean, I will be late", "Alex"},
      {"Book Monday, no wait, can you check my schedule", "Monday"},
      {"Please send the report to Sarah, sorry, to Michael instead.", "to Michael", "Sarah"},
      {"Send it to Nancy, sorry, to Bob instead", "Send it to Bob instead", "Nancy"},
      {"Please send the report to Sarah, sorry, Michael instead.", "report to Michael", "Sarah"},
      {"Let's meet on Tuesday, no wait, Thursday afternoon.", "Thursday", "Tuesday"},
      {"我们去上海，不对外公开", "上海，不对外公开"},
      {"周末去上海，不是昨天去的", "上海，不是昨天去的"},
      {"我们定在周二，不对，周四下午两点评审。", "周四", "周二"},
      {"我我我在家", "我在家", "我我"},
      {"这这这个有问题", "这个有问题", "这这"},
      {"I I can come in", "I can come in", "I I"},
      {"I I I think it is correct", "I think it is correct", "I I"},
      {"上午八点三十分开会", "8点30分"},
      {"我想要两三个人", "两三个人"},
      {"五六百元就行", "五六百元"},
  };
  bool ok = true;
  for (const auto& c : cases) {
    char text[512]{};
    syasr_postproc_apply(nullptr, editor, c.spoken, text, sizeof(text));
    const std::string_view result(text);
    if (result.find(c.required) == result.npos || (c.forbidden && result.find(c.forbidden) != result.npos)) {
      std::fprintf(stderr, "FAIL: %s -> %s, expected %s\n", c.spoken, text, c.required);
      ok = false;
    }
  }
  syasr_postproc_close(editor);
  return ok;
}

static bool check_display_format() {
  const struct { const char* text; const char* tight; const char* spaced; } cases[] = {
      {"我很 like这样的设计", "我很like这样的设计", "我很 like 这样的设计"},
      {"我很like这样的设计", "我很like这样的设计", "我很 like 这样的设计"},
      {"请打开 wifi,然后连接 vpn.", "请打开wifi，然后连接VPN。", "请打开 wifi，然后连接 VPN。"},
      {"今天 weather很好， let's go.", "今天weather很好，let's go。", "今天 weather 很好，let's go。"},
      {"I like it. 真的吗? yes!", "I like it。真的吗？yes！", "I like it。真的吗？yes！"},
      {"电话是123456.", "电话是123456。", "电话是123456。"},
      {"涨了 3.5倍, 在 8:30开始", "涨了3.5倍，在8:30开始", "涨了3.5倍，在8:30开始"},
      {"我用 node.js和 next.js.", "我用node.js和next.js。", "我用 node.js 和 next.js。"},
      {"他在 the U.S. 工作", "他在the U.S.工作", "他在 the U.S. 工作"},
      {"走 etc车道", "走ETC车道", "走 ETC 车道"},
      {"我见了 Mr. Smith.", "我见了Mr. Smith。", "我见了 Mr. Smith。"},
      {"我买了 iphone 15你呢", "我买了iphone 15你呢", "我买了 iphone 15 你呢"},
      {"你好 今天开会", "你好 今天开会", "你好 今天开会"},
      {"选项 a和选项 b你选哪个", "选项A和选项B你选哪个", "选项 A 和选项 B 你选哪个"},
      {"把 usb插到 pc上", "把USB插到PC上", "把 USB 插到 PC 上"},
      {"他做 it行业", "他做IT行业", "他做 IT 行业"},
      {"i like it很好", "I like it很好", "I like it 很好"},
      {"5g和 mp3和 3d", "5G和MP3和3D", "5G 和 MP3 和 3D"},
      {"字母 abcd和 x y z", "字母ABCD和X Y Z", "字母 ABCD 和 X Y Z"},
      {"发到 usb@api.com", "发到usb@api.com", "发到 usb@api.com"},
      {"the api returns a json response.", "the API returns a json response.", nullptr},
      {"my name is spelled l e o.", "my name is spelled L E O.", nullptr},
      {"a b c d", "A B C D", nullptr},
      {"i think i'm in the usa, it works", "I think I'm in the USA, it works", nullptr},
      {"5 km at 8 pm on the 3rd in the 90s", "5 km at 8 pm on the 3rd in the 90s", nullptr},
      {"ups and downs, etc.", "ups and downs, etc.", nullptr},
      {"an x-ray and an e-mail", "an x-ray and an e-mail", nullptr},
      {"iOS and GitHub", "iOS and GitHub", nullptr},
      {"", "", nullptr},
  };
  bool ok = true;
  const auto expect = [&](const char* text, int spaced, std::string_view expected) {
    char out[256];
    syasr_format_dictation(text, spaced, out, sizeof(out));
    if (std::string_view(out) == expected) return;
    std::fprintf(stderr, "FAIL: format(%s, %d) -> %s, expected %s\n", text, spaced, out,
                 std::string(expected).c_str());
    ok = false;
  };
  for (const auto& c : cases) {
    const char* spaced = c.spaced ? c.spaced : c.tight;
    expect(c.text, 0, c.tight);
    expect(c.text, 1, spaced);
    // Formatting again, or changing the setting, starts from the same words.
    expect(c.tight, 0, c.tight);
    expect(spaced, 1, spaced);
    expect(spaced, 0, c.tight);
  }
  return ok;
}

static bool check_ending() {
  struct Case {
    const char* text;
    std::string_view off, longer;
  };
  static constexpr Case cases[] = {
      {"我到了。", "我到了", "我到了"},
      {"你吃了吗？", "你吃了吗", "你吃了吗"},
      {"真的吗？！", "真的吗", "真的吗"},
      {"好的，我马上到。", "好的，我马上到", "好的，我马上到"},
      {"I'm on my way.", "I'm on my way", "I'm on my way"},
      {"他在U.S.", "他在U.S.", "他在U.S."},
      {"at 8 p.m.", "at 8 p.m.", "at 8 p.m."},
      {"用node.js.", "用node.js", "用node.js"},
      {"版本3.5。", "版本3.5", "版本3.5"},
      {"他说“好”", "他说“好”", "他说“好”"},
      {"嗯……", "嗯", "嗯"},
      {"我到了 ", "我到了", "我到了"},
      {"一二三四五六七八九十一二三四五。", "一二三四五六七八九十一二三四五", "一二三四五六七八九十一二三四五"},
      {"一二三四五六七八九十一二三四五六。", "一二三四五六七八九十一二三四五六", "一二三四五六七八九十一二三四五六。"},
      {"。", "", ""},
      {"", "", ""},
  };
  bool ok = true;
  const auto expect = [&](std::string text, int ending, std::string_view expected) {
    const std::string before = text;
    const size_t n = syasr_trim_ending(text.data(), text.size(), ending);
    if (n <= before.size() && std::string_view(text.c_str(), n) == expected && text[n] == 0) return;
    std::fprintf(stderr, "FAIL: ending(%s, %d) -> %s\n", before.c_str(), ending, text.c_str());
    ok = false;
  };
  for (const auto& c : cases) {
    expect(c.text, SYASR_ENDING_OFF, c.off);
    expect(c.text, SYASR_ENDING_LONG, c.longer);
    expect(c.text, SYASR_ENDING_ON, c.text);
  }
  return ok;
}

static bool write_synthetic_syasr(const std::filesystem::path& path) {
  constexpr uint32_t kNMels = 64;
  constexpr uint32_t kConvCh = 4;
  constexpr uint32_t kEncLayers = 1;
  constexpr uint32_t kEncDim = 32;
  constexpr uint32_t kEncHeads = 2;
  constexpr uint32_t kEncFfn = 64;
  constexpr uint32_t kDecLayers = 2;
  constexpr uint32_t kDecDim = 96;
  constexpr uint32_t kDecHeads = 3;
  constexpr uint32_t kDecKvHeads = 1;
  constexpr uint32_t kDecHeadDim = 32;
  constexpr uint32_t kDecFfn = 96;
  constexpr uint32_t kVocab = 80;

  // Build minimal ByteLevelBPE tokenizer JSON with 80 tokens (0..9 special, 10..79 printable ASCII).
  std::string tok_json = "{\"model\":{\"vocab\":{";
  const char* specials[10] = {"<pad>", "<bos>", "<eos>", "<as>", "<ae>", "<cs>", "<ce>", "<sm>", "<vb>", "<blk>"};
  for (uint32_t i = 0; i < kVocab; ++i) {
    if (i > 0) tok_json += ",";
    tok_json += "\"";
    if (i < 10) {
      tok_json += specials[i];
    } else {
      const char ch = static_cast<char>('a' + ((i - 10) % 26));
      const char tag = static_cast<char>('0' + ((i - 10) / 26));
      tok_json.push_back(ch);
      if (i >= 36) tok_json.push_back(tag);
    }
    tok_json += "\":" + std::to_string(i);
  }
  tok_json += "},\"merges\":[]}}";

  std::vector<uint8_t> weights;
  std::string index_json = "{";
  bool first_tensor = true;
  uint32_t rng = 0x12345678u;
  auto next_f = [&](float scale) -> float {
    rng = rng * 1664525u + 1013904223u;
    const float u = static_cast<float>((rng >> 8) & 0xFFFFu) / 32768.0f - 1.0f;
    return u * scale;
  };

  auto add_tensor_raw = [&](const std::string& name, const char* dtype,
                            const std::vector<size_t>& shape, const void* data, size_t nbytes) {
    while (weights.size() % 16 != 0) weights.push_back(0);
    const size_t rel_off = weights.size();
    const auto* bytes = static_cast<const uint8_t*>(data);
    weights.insert(weights.end(), bytes, bytes + nbytes);
    if (!first_tensor) index_json += ",";
    first_tensor = false;
    index_json += "\"" + name + "\":{\"offset\":";
    index_json += std::to_string(rel_off); // patched with weights_off below
    index_json += ",\"nbytes\":" + std::to_string(nbytes) + ",\"dtype\":\"" + dtype + "\",\"shape\":[";
    for (size_t i = 0; i < shape.size(); ++i) {
      if (i > 0) index_json += ",";
      index_json += std::to_string(shape[i]);
    }
    index_json += "]}";
  };

  auto add_f32 = [&](const std::string& name, const std::vector<size_t>& shape, float constant_val,
                     float rand_scale = 0.0f) {
    size_t n = 1;
    for (size_t d : shape) n *= d;
    std::vector<float> buf(n, constant_val);
    if (rand_scale > 0.0f) {
      for (float& v : buf) v = next_f(rand_scale);
    }
    add_tensor_raw(name, "f32", shape, buf.data(), buf.size() * sizeof(float));
  };

  // Encoder Conv2D subsampler + projections.
  add_f32("encoder.subsampler.conv1.weight", {kConvCh, 1, 3, 3}, 0.0f, 0.15f);
  add_f32("encoder.subsampler.conv1.bias", {kConvCh}, 0.0f);
  add_f32("encoder.subsampler.conv2.weight", {kConvCh, kConvCh, 3, 3}, 0.0f, 0.15f);
  add_f32("encoder.subsampler.conv2.bias", {kConvCh}, 0.0f);
  add_f32("encoder.subsampler.conv3.weight", {kConvCh, kConvCh, 3, 3}, 0.0f, 0.15f);
  add_f32("encoder.subsampler.conv3.bias", {kConvCh}, 0.0f);
  add_f32("encoder.subsampler.out_proj.weight", {kEncDim, kConvCh * 8}, 0.0f, 0.15f);
  add_f32("encoder.ln_post.weight", {kEncDim}, 1.0f);
  add_f32("encoder.ln_post.bias", {kEncDim}, 0.0f);
  add_f32("encoder.proj1.weight", {kEncDim, kEncDim}, 0.0f, 0.15f);
  add_f32("encoder.proj1.bias", {kEncDim}, 0.0f);
  add_f32("encoder.proj2.weight", {kDecDim, kEncDim}, 0.0f, 0.15f);
  add_f32("encoder.proj2.bias", {kDecDim}, 0.0f);
  add_f32("encoder.ctc_norm.weight", {kEncDim}, 1.0f);
  add_f32("encoder.ctc_proj.weight", {kDecDim, kEncDim}, 0.0f, 0.15f);

  for (uint32_t i = 0; i < kEncLayers; ++i) {
    const std::string p = "encoder.layers." + std::to_string(i) + ".";
    add_f32(p + "ln1.weight", {kEncDim}, 1.0f);
    add_f32(p + "ln1.bias", {kEncDim}, 0.0f);
    add_f32(p + "q_proj.weight", {kEncDim, kEncDim}, 0.0f, 0.15f);
    add_f32(p + "q_proj.bias", {kEncDim}, 0.0f);
    add_f32(p + "k_proj.weight", {kEncDim, kEncDim}, 0.0f, 0.15f);
    add_f32(p + "k_proj.bias", {kEncDim}, 0.0f);
    add_f32(p + "v_proj.weight", {kEncDim, kEncDim}, 0.0f, 0.15f);
    add_f32(p + "v_proj.bias", {kEncDim}, 0.0f);
    add_f32(p + "o_proj.weight", {kEncDim, kEncDim}, 0.0f, 0.15f);
    add_f32(p + "o_proj.bias", {kEncDim}, 0.0f);
    add_f32(p + "ln2.weight", {kEncDim}, 1.0f);
    add_f32(p + "ln2.bias", {kEncDim}, 0.0f);
    add_f32(p + "fc1.weight", {kEncFfn, kEncDim}, 0.0f, 0.15f);
    add_f32(p + "fc1.bias", {kEncFfn}, 0.0f);
    add_f32(p + "fc2.weight", {kEncDim, kEncFfn}, 0.0f, 0.15f);
    add_f32(p + "fc2.bias", {kEncDim}, 0.0f);
  }

  // Tied Q8Row embed_tokens [kVocab, kDecDim]: one-hot basis e_r so layer 0 FFN drives a
  // deterministic 70-token chain (10 -> 11 -> ... -> 79 -> EOS), exceeding prefill_len + 48.
  std::vector<uint8_t> emb_bytes(kVocab * sizeof(float) + kVocab * kDecDim, 0);
  auto* emb_scales = reinterpret_cast<float*>(emb_bytes.data());
  auto* emb_q = reinterpret_cast<int8_t*>(emb_bytes.data() + kVocab * sizeof(float));
  for (uint32_t r = 0; r < kVocab; ++r) {
    emb_scales[r] = 0.01f;
    emb_q[r * kDecDim + r] = 100;
  }
  add_tensor_raw("embed_tokens.weight", "q8_row", {kVocab, kDecDim}, emb_bytes.data(), emb_bytes.size());
  add_f32("norm.weight", {kDecDim}, 1.0f);

  std::vector<float> eye(kDecFfn * kDecDim, 0.0f);
  for (uint32_t d = 0; d < kDecDim; ++d) eye[d * kDecDim + d] = 1.0f;
  std::vector<float> shift(kDecDim * kDecFfn, 0.0f);
  shift[10 * kDecFfn + 7] = 6.0f; // <smooth> (7) -> 10
  shift[11 * kDecFfn + 8] = 6.0f; // <verbatim> (8) -> 11
  for (uint32_t r = 10; r + 1 < kVocab; ++r) {
    shift[(r + 1) * kDecFfn + r] = 6.0f;
  }
  shift[2 * kDecFfn + (kVocab - 1)] = 6.0f; // 79 -> <eos> (2)

  for (uint32_t i = 0; i < kDecLayers; ++i) {
    const std::string p = "layers." + std::to_string(i) + ".";
    add_f32(p + "input_layernorm.weight", {kDecDim}, 1.0f);
    add_f32(p + "q_proj.weight", {kDecHeads * kDecHeadDim, kDecDim}, 0.0f, 0.01f);
    add_f32(p + "k_proj.weight", {kDecKvHeads * kDecHeadDim, kDecDim}, 0.0f, 0.01f);
    add_f32(p + "v_proj.weight", {kDecKvHeads * kDecHeadDim, kDecDim}, 0.0f, 0.01f);
    add_f32(p + "o_proj.weight", {kDecDim, kDecHeads * kDecHeadDim}, 0.0f, 0.01f);
    add_f32(p + "q_norm.weight", {kDecHeadDim}, 1.0f);
    add_f32(p + "k_norm.weight", {kDecHeadDim}, 1.0f);
    add_f32(p + "post_attention_layernorm.weight", {kDecDim}, 1.0f);
    if (i == 0) {
      add_tensor_raw(p + "gate_proj.weight", "f32", {kDecFfn, kDecDim}, eye.data(), eye.size() * sizeof(float));
      add_tensor_raw(p + "up_proj.weight", "f32", {kDecFfn, kDecDim}, eye.data(), eye.size() * sizeof(float));
      add_tensor_raw(p + "down_proj.weight", "f32", {kDecDim, kDecFfn}, shift.data(), shift.size() * sizeof(float));
    } else {
      add_f32(p + "gate_proj.weight", {kDecFfn, kDecDim}, 0.0f, 0.01f);
      add_f32(p + "up_proj.weight", {kDecFfn, kDecDim}, 0.0f, 0.01f);
      add_f32(p + "down_proj.weight", {kDecDim, kDecFfn}, 0.0f, 0.01f);
    }
  }
  index_json += "}";

  constexpr size_t kHeaderSize = 256;
  const uint64_t tok_off = kHeaderSize;
  const uint64_t tok_len = tok_json.size();
  const uint64_t weights_off = ((tok_off + tok_len) + 15u) & ~uint64_t{15u};
  const uint64_t weights_len = weights.size();

  // Rebase relative tensor offsets in index_json by weights_off.
  std::string patched_index;
  patched_index.reserve(index_json.size() + 256);
  const std::string key = "\"offset\":";
  size_t pos = 0;
  while (pos < index_json.size()) {
    const size_t hit = index_json.find(key, pos);
    if (hit == std::string::npos) {
      patched_index.append(index_json, pos, std::string::npos);
      break;
    }
    patched_index.append(index_json, pos, hit - pos + key.size());
    size_t num_start = hit + key.size();
    size_t num_end = num_start;
    while (num_end < index_json.size() && index_json[num_end] >= '0' && index_json[num_end] <= '9') ++num_end;
    const uint64_t rel = std::strtoull(index_json.substr(num_start, num_end - num_start).c_str(), nullptr, 10);
    patched_index += std::to_string(weights_off + rel);
    pos = num_end;
  }

  const uint64_t index_off = weights_off + weights_len;
  const uint64_t index_len = patched_index.size();

#pragma pack(push, 1)
  struct RawHeader {
    char magic[4];
    uint32_t version, tier, flags, n_mels, conv_downsample, chunk_tokens, lookahead_tokens, left_window_tokens;
    uint32_t enc_layers, enc_dim, enc_heads, enc_ffn_dim, ctc_vocab_size, vocab_size;
    uint32_t dec_layers, dec_dim, dec_heads, dec_kv_heads, dec_head_dim, dec_ffn_dim;
    float rope_theta, rms_norm_eps;
    uint64_t tok_off, tok_len, vad_off, vad_len, weights_off, weights_len, index_off, index_len;
  };
#pragma pack(pop)
  RawHeader hdr{};
  std::memcpy(hdr.magic, "SYAR", 4);
  hdr.version = 1;
  hdr.tier = 0;
  hdr.flags = 0;
  hdr.n_mels = kNMels;
  hdr.conv_downsample = 8;
  hdr.chunk_tokens = 13;
  hdr.lookahead_tokens = 0;
  hdr.left_window_tokens = 52;
  hdr.enc_layers = kEncLayers;
  hdr.enc_dim = kEncDim;
  hdr.enc_heads = kEncHeads;
  hdr.enc_ffn_dim = kEncFfn;
  hdr.ctc_vocab_size = kVocab;
  hdr.vocab_size = kVocab;
  hdr.dec_layers = kDecLayers;
  hdr.dec_dim = kDecDim;
  hdr.dec_heads = kDecHeads;
  hdr.dec_kv_heads = kDecKvHeads;
  hdr.dec_head_dim = kDecHeadDim;
  hdr.dec_ffn_dim = kDecFfn;
  hdr.rope_theta = 10000.0f;
  hdr.rms_norm_eps = 1e-6f;
  hdr.tok_off = tok_off;
  hdr.tok_len = tok_len;
  hdr.vad_off = 0;
  hdr.vad_len = 0;
  hdr.weights_off = weights_off;
  hdr.weights_len = weights_len;
  hdr.index_off = index_off;
  hdr.index_len = index_len;

  std::ofstream out(path, std::ios::binary);
  if (!out) return false;
  char hdr_pad[kHeaderSize]{};
  std::memcpy(hdr_pad, &hdr, sizeof(hdr));
  out.write(hdr_pad, sizeof(hdr_pad));
  out.write(tok_json.data(), static_cast<std::streamsize>(tok_json.size()));
  const size_t pad_bytes = static_cast<size_t>(weights_off - (tok_off + tok_len));
  for (size_t i = 0; i < pad_bytes; ++i) out.put('\0');
  out.write(reinterpret_cast<const char*>(weights.data()), static_cast<std::streamsize>(weights.size()));
  out.write(patched_index.data(), static_cast<std::streamsize>(patched_index.size()));
  return out.good();
}

static bool check_decoder_scratch_and_kv_growth() {
  const auto model_path = std::filesystem::temp_directory_path() / "songyan-test-scratch-kv.syasr";
  if (!write_synthetic_syasr(model_path)) {
    std::fprintf(stderr, "FAIL: failed to write synthetic .syasr model\n");
    return false;
  }

  char err[256]{};
  syasr_model_t* model = syasr_model_open(model_path.c_str(), err, sizeof(err));
  std::filesystem::remove(model_path);
  if (!model) {
    std::fprintf(stderr, "FAIL: syasr_model_open on synthetic model: %s\n", err);
    return false;
  }

  syasr_session_t* session = syasr_session_create(model, 4);
  if (!session) {
    std::fprintf(stderr, "FAIL: syasr_session_create\n");
    syasr_model_close(model);
    return false;
  }

  // Synthesize a 2.56s speech-like signal (16 chunks of 160ms) + 0.64s silence (4 chunks)
  // so streaming previews, pause refresh, final decode, and KV cache growth all run.
  std::vector<int16_t> speech(16 * 2560);
  for (size_t i = 0; i < speech.size(); ++i) {
    const double t = static_cast<double>(i) / 16000.0;
    const double env = 0.6 + 0.4 * std::sin(2.0 * 3.14159265 * 3.5 * t);
    const double sig = std::sin(2.0 * 3.14159265 * (220.0 + 180.0 * std::sin(2.0 * 3.14159265 * 1.7 * t)) * t);
    speech[i] = static_cast<int16_t>(11000.0 * env * sig);
  }
  const std::vector<int16_t> silence(2560, 0);

  struct RunOut {
    int preview_count = 0;
    std::string last_preview;
    std::string smooth;
    std::string verbatim;
  };
  auto run_utterance = [&]() -> RunOut {
    RunOut out;
    syasr_session_begin(session, "ctx", SYASR_MODE_SMOOTH);
    char buf[4096]{};
    syasr_stream_result_t res{};
    for (size_t off = 0; off < speech.size(); off += 2560) {
      syasr_session_feed_pcm(session, speech.data() + off, 2560, buf, sizeof(buf), &res);
      if ((res.kind == SYASR_EVENT_PARTIAL_DRAFT || res.kind == SYASR_EVENT_SPEECH_END) && res.text_len > 0) {
        out.last_preview.assign(buf, res.text_len);
        out.preview_count++;
      }
    }
    for (int c = 0; c < 4; ++c) {
      syasr_session_feed_pcm(session, silence.data(), silence.size(), buf, sizeof(buf), &res);
      if ((res.kind == SYASR_EVENT_PARTIAL_DRAFT || res.kind == SYASR_EVENT_SPEECH_END) && res.text_len > 0) {
        out.last_preview.assign(buf, res.text_len);
        out.preview_count++;
      }
    }
    size_t len = 0;
    syasr_session_finish(session, buf, sizeof(buf), &len);
    out.smooth.assign(buf, len);
    syasr_session_rerun_mode(session, SYASR_MODE_VERBATIM, buf, sizeof(buf), &len);
    out.verbatim.assign(buf, len);
    return out;
  };

  bool ok = true;
  // Default mode: cold run, warm scratch-reuse run, and post-trim_memory run must match identically.
  const RunOut def1 = run_utterance();
  const RunOut def2 = run_utterance();
  syasr_session_trim_memory(session);
  const RunOut def3 = run_utterance();

  if (def1.preview_count < 2 || def1.smooth.size() < 60 || def1.verbatim.size() < 60 ||
      def1.smooth == def1.verbatim) {
    std::fprintf(stderr, "FAIL: expected multi-step previews (%d) and >48-token transcripts (smooth=%zu, verbatim=%zu)\n",
                 def1.preview_count, def1.smooth.size(), def1.verbatim.size());
    ok = false;
  }
  if (def1.last_preview != def2.last_preview || def1.smooth != def2.smooth || def1.verbatim != def2.verbatim ||
      def1.last_preview != def3.last_preview || def1.smooth != def3.smooth || def1.verbatim != def3.verbatim) {
    std::fprintf(stderr, "FAIL: default mode transcripts diverged across scratch reuse / trim_memory\n");
    ok = false;
  }

  // Low-memory mode (Q8_G32 KV + per-utterance DecoderScratch release): cold, warm, and post-trim must match.
  syasr_session_set_low_memory(session, 1);
  const RunOut low1 = run_utterance();
  const RunOut low2 = run_utterance();
  syasr_session_trim_memory(session);
  const RunOut low3 = run_utterance();

  if (low1.preview_count < 2 || low1.smooth.size() < 60 || low1.verbatim.size() < 60 ||
      low1.smooth == low1.verbatim) {
    std::fprintf(stderr, "FAIL: low_memory expected multi-step previews (%d) and >48-token transcripts (smooth=%zu, verbatim=%zu)\n",
                 low1.preview_count, low1.smooth.size(), low1.verbatim.size());
    ok = false;
  }
  if (low1.last_preview != low2.last_preview || low1.smooth != low2.smooth || low1.verbatim != low2.verbatim ||
      low1.last_preview != low3.last_preview || low1.smooth != low3.smooth || low1.verbatim != low3.verbatim) {
    std::fprintf(stderr, "FAIL: low_memory mode transcripts diverged across scratch release / trim_memory\n");
    ok = false;
  }

  // Switching back to default mode must release Q8 KV + scratch and match def1 identically.
  syasr_session_set_low_memory(session, 0);
  const RunOut def4 = run_utterance();
  if (def4.last_preview != def1.last_preview || def4.smooth != def1.smooth || def4.verbatim != def1.verbatim) {
    std::fprintf(stderr, "FAIL: switching back from low_memory diverged from default mode\n");
    ok = false;
  }

  syasr_session_trim_memory(session);
  syasr_session_destroy(session);
  syasr_model_close(model);
  return ok;
}

int main(int argc, char** argv) {
  if (!check_dictation_numbers() || !check_english_numbers() || !check_display_format() ||
      !check_ending() || !check_decoder_scratch_and_kv_growth()) return 1;
  if (argc < 2) return 0;
  if (std::string_view(argv[1]) == "--editor") return argc == 3 && check_standalone_editor(argv[2]) && check_nested_index(argv[2]) ? 0 : 1;
  char err[256] = {0};
  syasr_model_t* model = syasr_model_open(argv[1], err, sizeof(err));
  if (!model) {
    std::fprintf(stderr, "FAIL: syasr_model_open: %s\n", err);
    return 1;
  }
  syasr_model_info_t info{};
  if (syasr_model_get_info(model, &info) != 0) {
    std::fprintf(stderr, "FAIL: syasr_model_get_info\n");
    syasr_model_close(model);
    return 1;
  }
  std::printf(
      "OK: opened .syasr v%u tier=%u mels=%u enc=%uL*%uD dec=%uL*%uD vocab=%u size=%.2f MB\n",
      info.version,
      info.tier,
      info.n_mels,
      info.enc_layers,
      info.enc_dim,
      info.dec_layers,
      info.dec_dim,
      info.vocab_size,
      static_cast<double>(info.file_size_bytes) / (1024.0 * 1024.0));

  syasr_session_t* session = syasr_session_create(model, 4);
  if (!session) {
    std::fprintf(stderr, "FAIL: syasr_session_create\n");
    syasr_model_close(model);
    return 1;
  }
  syasr_session_begin(session, "热词:松烟输入法", SYASR_MODE_SMOOTH);

  // Feed 0.64s synthetic sine wave (speech energy) + 0.64s silence -> verify VAD start & end
  std::vector<int16_t> tone(2560);
  for (size_t i = 0; i < tone.size(); ++i) {
    tone[i] = static_cast<int16_t>(12000.0 * std::sin(2.0 * 3.14159265 * 440.0 * static_cast<double>(i) / 16000.0));
  }
  std::vector<int16_t> silence(2560, 0);

  bool saw_start = false;
  bool saw_end = false;
  char text_buf[512];
  syasr_stream_result_t res{};
  for (int c = 0; c < 4; ++c) {
    syasr_session_feed_pcm(session, tone.data(), tone.size(), text_buf, sizeof(text_buf), &res);
    if (res.kind == SYASR_EVENT_SPEECH_START) saw_start = true;
  }
  for (int c = 0; c < 4; ++c) {
    syasr_session_feed_pcm(session, silence.data(), silence.size(), text_buf, sizeof(text_buf), &res);
    if (res.kind == SYASR_EVENT_SPEECH_END) saw_end = true;
  }
  if (!saw_start || !saw_end) {
    std::fprintf(stderr, "FAIL: expected VAD start=%d end=%d\n", saw_start, saw_end);
    return 1;
  }
  size_t out_len = 0;
  syasr_session_finish(session, text_buf, sizeof(text_buf), &out_len);

  // Regression: immediate loud speech onset on chunk 0 followed by softer fast syllables
  // (rms ~0.026) must NOT lock noise_floor high or fire premature SPEECH_END.
  syasr_session_begin(session, "", SYASR_MODE_SMOOTH);
  std::vector<int16_t> soft_speech(2560);
  for (size_t i = 0; i < soft_speech.size(); ++i) {
    soft_speech[i] =
        static_cast<int16_t>(1200.0 * std::sin(2.0 * 3.14159265 * 440.0 * static_cast<double>(i) / 16000.0));
  }
  bool premature_end = false;
  for (int c = 0; c < 2; ++c) {
    syasr_session_feed_pcm(session, tone.data(), tone.size(), text_buf, sizeof(text_buf), &res);
  }
  for (int c = 0; c < 6; ++c) {
    syasr_session_feed_pcm(session, soft_speech.data(), soft_speech.size(), text_buf, sizeof(text_buf), &res);
    if (res.kind == SYASR_EVENT_SPEECH_END || res.vad_active == 0) premature_end = true;
  }
  if (premature_end) {
    std::fprintf(stderr, "FAIL: immediate loud onset caused premature SPEECH_END on soft fast speech\n");
    return 1;
  }

  syasr_session_trim_memory(session);
  syasr_session_destroy(session);
  syasr_model_close(model);
  std::printf("OK: streaming Mel + VAD + fast-onset regression + trim_memory verified!\n");
  return 0;
}
