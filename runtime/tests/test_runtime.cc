// SPDX-License-Identifier: GPL-3.0-only
#include "songyan_asr.h"
#include "../src/english_numerals.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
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

namespace {

// Self-contained synthetic .syasr v1 model generator (with kFlagDualWindow enabled) so ctest
// exercises full streaming Mel + 104-token encoder window + causal decoder KV prefix caching
// without requiring external model weights.
bool write_synthetic_syasr(const std::filesystem::path& out_path) {
  constexpr uint32_t kFlagDualWindow = 1u << 5;
  constexpr uint32_t n_mels = 128;
  constexpr uint32_t conv_ch = 16;
  constexpr uint32_t enc_layers = 2;
  constexpr uint32_t enc_dim = 64;
  constexpr uint32_t enc_heads = 4;
  constexpr uint32_t enc_ffn = 128;
  constexpr uint32_t dec_layers = 2;
  constexpr uint32_t dec_dim = 64;
  constexpr uint32_t dec_heads = 4;
  constexpr uint32_t dec_kv_heads = 2;
  constexpr uint32_t dec_head_dim = 32;
  constexpr uint32_t dec_ffn = 128;
  constexpr uint32_t vocab_size = 64;

  // Build minimal valid HuggingFace tokenizer.json
  std::string tok_json = "{\"model\":{\"vocab\":{";
  const char* specials[] = {
      "<pad>", "<bos>", "<eos>", "<audio_start>", "<audio_end>",
      "<ctx_start>", "<ctx_end>", "<smooth>", "<verbatim>", "<blank>"};
  for (uint32_t i = 0; i < 10; ++i) {
    if (i > 0) tok_json += ",";
    tok_json += "\"" + std::string(specials[i]) + "\":" + std::to_string(i);
  }
  const std::string alphabet = "abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ_-";
  for (uint32_t i = 10; i < vocab_size; ++i) {
    tok_json += ",\"";
    tok_json.push_back(alphabet[(i - 10) % alphabet.size()]);
    tok_json += "\":" + std::to_string(i);
  }
  tok_json += "},\"merges\":[]},\"added_tokens\":[]}";

  uint32_t rng = 0x51A50001u;
  auto next_f32 = [&](float scale) -> float {
    rng = rng * 1664525u + 1013904223u;
    const float u = static_cast<float>(rng >> 8) / static_cast<float>(1u << 24) - 0.5f;
    return u * 2.0f * scale;
  };

  struct TensorRec {
    std::string name;
    std::string dtype;
    std::vector<size_t> shape;
    std::vector<uint8_t> bytes;
  };
  std::vector<TensorRec> tensors;

  auto add_f32 = [&](std::string name, std::vector<size_t> shape, float scale, bool ones = false, bool zeros = false) {
    size_t count = 1;
    for (size_t d : shape) count *= d;
    std::vector<float> vals(count, zeros ? 0.0f : 1.0f);
    if (!ones && !zeros) {
      for (size_t i = 0; i < count; ++i) vals[i] = next_f32(scale);
    }
    std::vector<uint8_t> bytes(count * sizeof(float));
    std::memcpy(bytes.data(), vals.data(), bytes.size());
    tensors.push_back({std::move(name), "f32", std::move(shape), std::move(bytes)});
  };

  const size_t h_out = (((n_mels - 1) / 2 + 1 - 1) / 2 + 1 - 1) / 2 + 1;
  const size_t flat_dim = conv_ch * h_out;

  add_f32("encoder.subsampler.conv1.weight", {conv_ch, 1, 3, 3}, 0.12f);
  add_f32("encoder.subsampler.conv1.bias", {conv_ch}, 0.0f, false, true);
  add_f32("encoder.subsampler.conv2.weight", {conv_ch, conv_ch, 3, 3}, 0.08f);
  add_f32("encoder.subsampler.conv2.bias", {conv_ch}, 0.0f, false, true);
  add_f32("encoder.subsampler.conv3.weight", {conv_ch, conv_ch, 3, 3}, 0.08f);
  add_f32("encoder.subsampler.conv3.bias", {conv_ch}, 0.0f, false, true);
  add_f32("encoder.subsampler.out_proj.weight", {enc_dim, flat_dim}, 0.04f);

  for (uint32_t i = 0; i < enc_layers; ++i) {
    std::string p = "encoder.layers." + std::to_string(i) + ".";
    add_f32(p + "ln1.weight", {enc_dim}, 0.0f, true);
    add_f32(p + "ln1.bias", {enc_dim}, 0.0f, false, true);
    for (const char* proj : {"q_proj", "k_proj", "v_proj", "o_proj"}) {
      add_f32(p + proj + ".weight", {enc_dim, enc_dim}, 0.06f);
      add_f32(p + proj + ".bias", {enc_dim}, 0.0f, false, true);
    }
    add_f32(p + "ln2.weight", {enc_dim}, 0.0f, true);
    add_f32(p + "ln2.bias", {enc_dim}, 0.0f, false, true);
    add_f32(p + "fc1.weight", {enc_ffn, enc_dim}, 0.06f);
    add_f32(p + "fc1.bias", {enc_ffn}, 0.0f, false, true);
    add_f32(p + "fc2.weight", {enc_dim, enc_ffn}, 0.06f);
    add_f32(p + "fc2.bias", {enc_dim}, 0.0f, false, true);
  }

  add_f32("encoder.ln_post.weight", {enc_dim}, 0.0f, true);
  add_f32("encoder.ln_post.bias", {enc_dim}, 0.0f, false, true);
  add_f32("encoder.proj1.weight", {enc_dim, enc_dim}, 0.06f);
  add_f32("encoder.proj1.bias", {enc_dim}, 0.0f, false, true);
  add_f32("encoder.proj2.weight", {dec_dim, enc_dim}, 0.06f);
  add_f32("encoder.proj2.bias", {dec_dim}, 0.0f, false, true);

  const size_t q_dim = dec_heads * dec_head_dim;
  const size_t kv_dim = dec_kv_heads * dec_head_dim;
  for (uint32_t i = 0; i < dec_layers; ++i) {
    std::string p = "layers." + std::to_string(i) + ".";
    add_f32(p + "input_layernorm.weight", {dec_dim}, 0.0f, true);
    add_f32(p + "q_proj.weight", {q_dim, dec_dim}, 0.06f);
    add_f32(p + "k_proj.weight", {kv_dim, dec_dim}, 0.06f);
    add_f32(p + "v_proj.weight", {kv_dim, dec_dim}, 0.06f);
    add_f32(p + "o_proj.weight", {dec_dim, q_dim}, 0.06f);
    add_f32(p + "q_norm.weight", {dec_head_dim}, 0.0f, true);
    add_f32(p + "k_norm.weight", {dec_head_dim}, 0.0f, true);
    add_f32(p + "post_attention_layernorm.weight", {dec_dim}, 0.0f, true);
    add_f32(p + "gate_proj.weight", {dec_ffn, dec_dim}, 0.06f);
    add_f32(p + "up_proj.weight", {dec_ffn, dec_dim}, 0.06f);
    add_f32(p + "down_proj.weight", {dec_dim, dec_ffn}, 0.06f);
  }

  // Q8Row embed_tokens: [vocab_size * float32 scales] + [vocab_size * dec_dim * int8]
  {
    std::vector<uint8_t> emb_bytes(vocab_size * sizeof(float) + vocab_size * dec_dim);
    std::vector<float> scales(vocab_size, 0.1f / 127.0f);
    std::memcpy(emb_bytes.data(), scales.data(), vocab_size * sizeof(float));
    int8_t* q = reinterpret_cast<int8_t*>(emb_bytes.data() + vocab_size * sizeof(float));
    for (uint32_t r = 0; r < vocab_size; ++r) {
      for (uint32_t c = 0; c < dec_dim; ++c) {
        rng = rng * 1664525u + 1013904223u;
        q[r * dec_dim + c] = static_cast<int8_t>(static_cast<int32_t>((rng >> 24) & 0x7Fu) - 64);
      }
    }
    // Keep <eos> (row 2) competitive enough to terminate cleanly after several tokens
    for (uint32_t c = 0; c < dec_dim; ++c) {
      q[2 * dec_dim + c] = static_cast<int8_t>((c % 4 == 0) ? 24 : -4);
    }
    tensors.push_back({"embed_tokens.weight", "q8_row", {vocab_size, dec_dim}, std::move(emb_bytes)});
  }
  add_f32("norm.weight", {dec_dim}, 0.0f, true);

  auto align16 = [](uint64_t x) -> uint64_t { return (x + 15u) & ~uint64_t{15u}; };

  const uint64_t tok_off = 256;
  const uint64_t tok_len = tok_json.size();
  const uint64_t vad_off = align16(tok_off + tok_len);
  const uint64_t vad_len = 0;
  const uint64_t weights_off = align16(vad_off + vad_len);

  uint64_t cur = weights_off;
  std::string index_json = "{";
  std::vector<uint64_t> offsets;
  offsets.reserve(tensors.size());
  for (size_t i = 0; i < tensors.size(); ++i) {
    cur = align16(cur);
    offsets.push_back(cur);
    if (i > 0) index_json += ",";
    index_json += "\"" + tensors[i].name + "\":{\"offset\":" + std::to_string(cur) +
                  ",\"nbytes\":" + std::to_string(tensors[i].bytes.size()) +
                  ",\"dtype\":\"" + tensors[i].dtype + "\",\"shape\":[";
    for (size_t s = 0; s < tensors[i].shape.size(); ++s) {
      if (s > 0) index_json += ",";
      index_json += std::to_string(tensors[i].shape[s]);
    }
    index_json += "]}";
    cur += tensors[i].bytes.size();
  }
  index_json += "}";

  const uint64_t weights_len = cur - weights_off;
  const uint64_t index_off = align16(cur);
  const uint64_t index_len = index_json.size();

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
  static_assert(sizeof(RawHeader) <= 256, "RawHeader too large");

  RawHeader hdr{};
  std::memcpy(hdr.magic, "SYAR", 4);
  hdr.version = 1;
  hdr.tier = 0;
  hdr.flags = kFlagDualWindow;
  hdr.n_mels = n_mels;
  hdr.conv_downsample = 8;
  hdr.chunk_tokens = 13;
  hdr.lookahead_tokens = 0;
  hdr.left_window_tokens = 104;
  hdr.enc_layers = enc_layers;
  hdr.enc_dim = enc_dim;
  hdr.enc_heads = enc_heads;
  hdr.enc_ffn_dim = enc_ffn;
  hdr.ctc_vocab_size = 0;
  hdr.vocab_size = vocab_size;
  hdr.dec_layers = dec_layers;
  hdr.dec_dim = dec_dim;
  hdr.dec_heads = dec_heads;
  hdr.dec_kv_heads = dec_kv_heads;
  hdr.dec_head_dim = dec_head_dim;
  hdr.dec_ffn_dim = dec_ffn;
  hdr.rope_theta = 1000000.0f;
  hdr.rms_norm_eps = 1e-6f;
  hdr.tok_off = tok_off;
  hdr.tok_len = tok_len;
  hdr.vad_off = vad_off;
  hdr.vad_len = vad_len;
  hdr.weights_off = weights_off;
  hdr.weights_len = weights_len;
  hdr.index_off = index_off;
  hdr.index_len = index_len;

  std::ofstream ofs(out_path, std::ios::binary);
  if (!ofs) return false;
  char hdr_buf[256]{};
  std::memcpy(hdr_buf, &hdr, sizeof(hdr));
  ofs.write(hdr_buf, 256);
  ofs.write(tok_json.data(), static_cast<std::streamsize>(tok_json.size()));

  auto pad_to = [&](uint64_t target) {
    const uint64_t pos = static_cast<uint64_t>(ofs.tellp());
    if (target > pos) {
      std::vector<char> zeros(static_cast<size_t>(target - pos), 0);
      ofs.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
    }
  };
  for (size_t i = 0; i < tensors.size(); ++i) {
    pad_to(offsets[i]);
    ofs.write(reinterpret_cast<const char*>(tensors[i].bytes.data()),
              static_cast<std::streamsize>(tensors[i].bytes.size()));
  }
  pad_to(index_off);
  ofs.write(index_json.data(), static_cast<std::streamsize>(index_json.size()));
  return ofs.good();
}

std::vector<int16_t> make_speech_signal(
    double duration_s,
    double f0_hz,
    double late_loud_burst_s = -1.0) {
  const size_t n = static_cast<size_t>(duration_s * 16000.0);
  std::vector<int16_t> pcm(n);
  for (size_t i = 0; i < n; ++i) {
    const double t = static_cast<double>(i) / 16000.0;
    double amp = (t < 1.5) ? 14000.0 : (8000.0 + 3500.0 * std::sin(2.0 * 3.14159265 * 1.9 * t));
    if (late_loud_burst_s > 0.0 && t >= late_loud_burst_s && t < late_loud_burst_s + 0.5) {
      amp = 26000.0; // Forces a mel_max_log shift after earlier windows were cached
    }
    const double sig =
        0.55 * std::sin(2.0 * 3.14159265 * (f0_hz + 60.0 * std::sin(2.0 * 3.14159265 * 0.6 * t)) * t) +
        0.30 * std::sin(2.0 * 3.14159265 * (f0_hz * 2.3) * t) +
        0.15 * std::sin(2.0 * 3.14159265 * (f0_hz * 4.1) * t);
    pcm[i] = static_cast<int16_t>(std::clamp(amp * sig, -32767.0, 32767.0));
  }
  return pcm;
}

// Reference uncached decode: feeds the exact same PCM into a fresh session and flushes all
// incremental caches via low_memory toggle right before syasr_session_finish().
void run_uncached_reference(
    const syasr_model_t* model,
    const std::vector<int16_t>& pcm,
    const char* context,
    bool low_memory,
    std::string& out_smooth,
    std::string& out_verbatim) {
  syasr_session_t* ref = syasr_session_create(model, 2);
  syasr_session_set_low_memory(ref, low_memory ? 1 : 0);
  syasr_session_begin(ref, context, SYASR_MODE_SMOOTH);
  char buf[4096]{};
  syasr_stream_result_t res{};
  // Feed in one call (VAD still runs in 2560-sample sub-frames, matching chunked pcm_utterance).
  syasr_session_feed_pcm(ref, pcm.data(), pcm.size(), buf, sizeof(buf), &res);
  // Force full invalidation of all incremental caches while preserving pcm_utterance.
  syasr_session_set_low_memory(ref, low_memory ? 0 : 1);
  syasr_session_set_low_memory(ref, low_memory ? 1 : 0);

  size_t len = 0;
  syasr_session_finish(ref, buf, sizeof(buf), &len);
  out_smooth.assign(buf, len);

  size_t vlen = 0;
  syasr_session_rerun_mode(ref, SYASR_MODE_VERBATIM, buf, sizeof(buf), &vlen);
  out_verbatim.assign(buf, vlen);

  syasr_session_destroy(ref);
}

bool check_streaming_cache_regressions() {
  const auto model_path = std::filesystem::temp_directory_path() / "songyan-test-cache-regress.syasr";
  if (!write_synthetic_syasr(model_path)) {
    std::fprintf(stderr, "FAIL: could not write synthetic .syasr model\n");
    return false;
  }

  char err[256]{};
  syasr_model_t* model = syasr_model_open(model_path.c_str(), err, sizeof(err));
  std::filesystem::remove(model_path);
  if (!model) {
    std::fprintf(stderr, "FAIL: syasr_model_open(synthetic): %s\n", err);
    return false;
  }

  bool ok = true;
  constexpr size_t kChunk = 2560; // 160 ms

  // 1. Streaming vs uncached equivalence across short (2.5s), >8s (10.0s), >16s (18.0s),
  //    and late-loud-burst (10.0s with mel_max_log shift at 9.0s) in BOTH default & low_memory modes.
  struct UtteranceCase {
    const char* name;
    double dur_s;
    double f0;
    double burst_s;
  };
  const UtteranceCase cases[] = {
      {"short_2.5s", 2.5, 220.0, -1.0},
      {"medium_10s_1win", 10.0, 260.0, -1.0},
      {"long_18s_2win", 18.0, 310.0, -1.0},
      {"max_log_shift_10s", 10.0, 240.0, 9.0},
  };

  for (bool low_mem : {false, true}) {
    syasr_session_t* sess = syasr_session_create(model, 2);
    syasr_session_set_low_memory(sess, low_mem ? 1 : 0);

    for (const auto& c : cases) {
      auto pcm = make_speech_signal(c.dur_s, c.f0, c.burst_s);
      syasr_session_begin(sess, "ctx", SYASR_MODE_SMOOTH);
      char buf[4096]{};
      syasr_stream_result_t res{};
      int drafts = 0;
      for (size_t off = 0; off < pcm.size(); off += kChunk) {
        const size_t n = std::min(kChunk, pcm.size() - off);
        syasr_session_feed_pcm(sess, pcm.data() + off, n, buf, sizeof(buf), &res);
        if (res.kind == SYASR_EVENT_PARTIAL_DRAFT) drafts++;
      }
      if (c.dur_s >= 8.0 && drafts < 3) {
        std::fprintf(stderr, "FAIL [%s low_mem=%d]: expected multiple streaming previews, got %d\n",
                     c.name, low_mem ? 1 : 0, drafts);
        ok = false;
      }
      size_t slen = 0;
      syasr_session_finish(sess, buf, sizeof(buf), &slen);
      std::string stream_smooth(buf, slen);

      size_t vlen = 0;
      syasr_session_rerun_mode(sess, SYASR_MODE_VERBATIM, buf, sizeof(buf), &vlen);
      std::string stream_verb(buf, vlen);

      std::string ref_smooth, ref_verb;
      run_uncached_reference(model, pcm, "ctx", low_mem, ref_smooth, ref_verb);

      if (stream_smooth != ref_smooth || stream_verb != ref_verb) {
        std::fprintf(stderr,
                     "FAIL [%s low_mem=%d]: streaming mismatch!\n"
                     "  stream_smooth='%s' vs ref_smooth='%s'\n"
                     "  stream_verb  ='%s' vs ref_verb  ='%s'\n",
                     c.name, low_mem ? 1 : 0,
                     stream_smooth.c_str(), ref_smooth.c_str(),
                     stream_verb.c_str(), ref_verb.c_str());
        ok = false;
      }
    }
    syasr_session_destroy(sess);
  }

  // 2. Cache invalidation regressions:
  //    (a) Pre-speech lead-in trimming (> 3.0s silence before speech onset)
  //    (b) Mid-session syasr_session_set_context
  //    (c) syasr_session_begin isolation between utterances
  //    (d) syasr_session_trim_memory recovery
  //    (e) Mid-session syasr_session_set_low_memory toggle
  {
    syasr_session_t* sess = syasr_session_create(model, 2);
    char buf[4096]{};
    syasr_stream_result_t res{};

    // (a) Pre-speech lead-in trimming: 4.0s silence + 9.0s speech
    std::vector<int16_t> lead_silence(16000 * 4, 0);
    auto speech_a = make_speech_signal(9.0, 230.0);
    std::vector<int16_t> lead_plus_a;
    lead_plus_a.insert(lead_plus_a.end(), lead_silence.begin(), lead_silence.end());
    lead_plus_a.insert(lead_plus_a.end(), speech_a.begin(), speech_a.end());

    syasr_session_begin(sess, "", SYASR_MODE_SMOOTH);
    for (size_t off = 0; off < lead_plus_a.size(); off += kChunk) {
      syasr_session_feed_pcm(sess, lead_plus_a.data() + off, std::min(kChunk, lead_plus_a.size() - off),
                             buf, sizeof(buf), &res);
    }
    size_t len = 0;
    syasr_session_finish(sess, buf, sizeof(buf), &len);
    std::string got_lead(buf, len);
    std::string ref_lead_s, ref_lead_v;
    run_uncached_reference(model, lead_plus_a, "", false, ref_lead_s, ref_lead_v);
    if (got_lead != ref_lead_s) {
      std::fprintf(stderr, "FAIL [pre-speech trim]: got='%s' expected='%s'\n", got_lead.c_str(), ref_lead_s.c_str());
      ok = false;
    }

    // (b) Mid-session syasr_session_set_context after 9.0s (past 8s window boundary)
    auto speech_ctx = make_speech_signal(10.5, 290.0);
    const size_t split_at = 16000 * 9;
    syasr_session_begin(sess, "alpha", SYASR_MODE_SMOOTH);
    for (size_t off = 0; off < split_at; off += kChunk) {
      syasr_session_feed_pcm(sess, speech_ctx.data() + off, std::min(kChunk, split_at - off),
                             buf, sizeof(buf), &res);
    }
    syasr_session_set_context(sess, "beta_context_update");
    for (size_t off = split_at; off < speech_ctx.size(); off += kChunk) {
      syasr_session_feed_pcm(sess, speech_ctx.data() + off, std::min(kChunk, speech_ctx.size() - off),
                             buf, sizeof(buf), &res);
    }
    syasr_session_finish(sess, buf, sizeof(buf), &len);
    std::string got_ctx(buf, len);
    std::string ref_ctx_s, ref_ctx_v;
    run_uncached_reference(model, speech_ctx, "beta_context_update", false, ref_ctx_s, ref_ctx_v);
    if (got_ctx != ref_ctx_s) {
      std::fprintf(stderr, "FAIL [mid-session set_context]: got='%s' expected='%s'\n",
                   got_ctx.c_str(), ref_ctx_s.c_str());
      ok = false;
    }

    // (c) syasr_session_begin isolation + (d) syasr_session_trim_memory recovery
    auto speech_b = make_speech_signal(10.0, 370.0);
    syasr_session_trim_memory(sess);
    syasr_session_begin(sess, "ctx2", SYASR_MODE_SMOOTH);
    for (size_t off = 0; off < speech_b.size(); off += kChunk) {
      syasr_session_feed_pcm(sess, speech_b.data() + off, std::min(kChunk, speech_b.size() - off),
                             buf, sizeof(buf), &res);
    }
    syasr_session_finish(sess, buf, sizeof(buf), &len);
    std::string got_b(buf, len);
    std::string ref_b_s, ref_b_v;
    run_uncached_reference(model, speech_b, "ctx2", false, ref_b_s, ref_b_v);
    if (got_b != ref_b_s) {
      std::fprintf(stderr, "FAIL [trim_memory + begin]: got='%s' expected='%s'\n",
                   got_b.c_str(), ref_b_s.c_str());
      ok = false;
    }

    // (e) Mid-session syasr_session_set_low_memory toggle after 9.0s
    syasr_session_begin(sess, "ctx2", SYASR_MODE_SMOOTH);
    for (size_t off = 0; off < split_at; off += kChunk) {
      syasr_session_feed_pcm(sess, speech_ctx.data() + off, std::min(kChunk, split_at - off),
                             buf, sizeof(buf), &res);
    }
    syasr_session_set_low_memory(sess, 1);
    for (size_t off = split_at; off < speech_ctx.size(); off += kChunk) {
      syasr_session_feed_pcm(sess, speech_ctx.data() + off, std::min(kChunk, speech_ctx.size() - off),
                             buf, sizeof(buf), &res);
    }
    syasr_session_finish(sess, buf, sizeof(buf), &len);
    std::string got_toggle(buf, len);
    std::string ref_toggle_s, ref_toggle_v;
    run_uncached_reference(model, speech_ctx, "ctx2", true, ref_toggle_s, ref_toggle_v);
    if (got_toggle != ref_toggle_s) {
      std::fprintf(stderr, "FAIL [mid-session set_low_memory]: got='%s' expected='%s'\n",
                   got_toggle.c_str(), ref_toggle_s.c_str());
      ok = false;
    }

    syasr_session_destroy(sess);
  }

  syasr_model_close(model);
  return ok;
}

} // namespace

int main(int argc, char** argv) {
  if (!check_dictation_numbers() || !check_english_numbers() || !check_display_format() ||
      !check_ending() || !check_streaming_cache_regressions()) return 1;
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
