// SPDX-License-Identifier: GPL-3.0-only
#include "songyan_asr.h"
#include "../src/english_numerals.h"
#include "../src/mobile_conformer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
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

template<uint32_t MEL, uint32_t D, bool smooth>
static bool check_conformer_frontend_case(const std::vector<float>& pcm, bool scale_input) {
  using namespace songyan;
  using namespace songyan::mobile::conformer;
  using FE = Frontend<MEL, D, smooth>;
  constexpr uint32_t WIDTH = FE::WIDTH;

  std::mt19937 gen(MEL * 1000u + (smooth ? 17u : 3u) + (scale_input ? 5u : 0u));
  std::uniform_real_distribution<float> dist(-0.25f, 0.25f);
  std::uniform_real_distribution<float> pos_dist(0.01f, 0.5f);
  std::uniform_int_distribution<int> qdist(-60, 60);

  std::vector<float> filters(MEL * FE::BINS);
  for (auto& v : filters) v = pos_dist(gen);

  std::vector<float> start_w(9 * C), start_b(C);
  std::vector<float> first_w(9 * C), first_b(C), first_proj_b(C), first_proj_s(C);
  std::vector<int8_t> first_proj_w(static_cast<size_t>(C) * C);
  std::vector<float> second_w(9 * C), second_b(C), second_proj_b(C), second_proj_s(C);
  std::vector<int8_t> second_proj_w(static_cast<size_t>(C) * C);
  std::vector<float> proj_b(D), proj_s(D);
  std::vector<int8_t> proj_w(static_cast<size_t>(D) * WIDTH * C);

  auto fill_kernel = [&](Kernel& k, std::vector<float>& w, std::vector<float>& b) {
    for (auto& v : w) v = dist(gen);
    for (auto& v : b) v = dist(gen);
    k.weights = w.data();
    k.bias = b.data();
  };
  auto fill_linear = [&](songyan::mobile::features::Linear& l, uint32_t rows, uint32_t cols,
                         std::vector<int8_t>& w, std::vector<float>& s, std::vector<float>& b) {
    const float s_base = 0.02f / std::sqrt(float(cols));
    for (auto& v : w) v = static_cast<int8_t>(qdist(gen));
    for (auto& v : s) v = s_base * (1.f + pos_dist(gen));
    for (auto& v : b) v = dist(gen);
    l.w.rows = rows;
    l.w.cols = cols;
    l.w.is_int4 = false;
    l.w.data = reinterpret_cast<const uint8_t*>(w.data());
    l.w.scales = s.data();
    l.bias = b.data();
  };

  FE fe;
  fe.filters = filters.data();
  fill_kernel(fe.start, start_w, start_b);
  fill_kernel(fe.first.kernel, first_w, first_b);
  fill_linear(fe.first.project, C, C, first_proj_w, first_proj_s, first_proj_b);
  fill_kernel(fe.second.kernel, second_w, second_b);
  fill_linear(fe.second.project, C, C, second_proj_w, second_proj_s, second_proj_b);
  fill_linear(fe.projection, D, WIDTH * C, proj_w, proj_s, proj_b);

  static const songyan::mobile::features::Spectrum spec(true);
  auto serial_mel = [&](uint32_t samples) {
    const uint32_t n = samples / 160;
    std::vector<float> out(n * MEL);
    for (uint32_t t = 0; t < n; ++t) {
      float fft[FE::FFT]{}, power[FE::BINS];
      for (uint32_t j = 0; j < 400; ++j) {
        const int index = int(160 * t + j) - 200;
        if (index < 0 || index >= int(samples)) continue;
        const float x = pcm[index] - (index ? .97f * pcm[index - 1] : 0.f);
        fft[spec.reverse[j + 56]] = x * spec.window[j];
      }
      spec.transform(fft, power, FE::BINS);
      for (uint32_t b = 0; b < MEL; ++b) {
        float s = 0.f;
        const float* f = filters.data() + b * FE::BINS;
        for (uint32_t j = 0; j < FE::BINS; ++j) s += power[j] * f[j];
        out[t * MEL + b] = std::log(s + 0x1p-24f);
      }
    }
    for (uint32_t b = 0; b < MEL; ++b) {
      double mean = 0, sum = 0;
      for (uint32_t t = 0; t < n; ++t) mean += out[t * MEL + b];
      mean /= n;
      for (uint32_t t = 0; t < n; ++t) {
        const double d = out[t * MEL + b] - mean;
        sum += d * d;
      }
      const float scale = float(1. / (std::sqrt(sum / (n - 1)) + 1.e-5));
      for (uint32_t t = 0; t < n; ++t) out[t * MEL + b] = (out[t * MEL + b] - float(mean)) * scale;
    }
    return out;
  };

  auto serial_encode = [&](uint32_t samples, const songyan::mobile::Floats& input) {
    const uint32_t n1 = (samples / 160 + 1) / 2, n2 = (n1 + 1) / 2, n3 = (n2 + 1) / 2;
    std::vector<float> a(3 * 4 * WIDTH * C), b(3 * 2 * WIDTH * C);
    std::vector<float> temp1(2 * WIDTH * C), temp2(WIDTH * C), row(WIDTH * C), flat(TILE * WIDTH * C);
    std::vector<float> encoded(n3 * D);
    QuantScratch ref_q;
    uint32_t a_pos = 0, b_pos = 0;
    auto serial_first = [&](uint32_t t, float* out) {
      for (uint32_t x = 0; x < WIDTH * 4; ++x) {
        float* r = out + x * C;
        std::copy_n(fe.start.bias, C, r);
        for (uint32_t i = 0; i < 3; ++i) {
          if (2 * t + i == 0 || 2 * t + i - 1 >= input.size() / MEL) continue;
          const float* src = input.data() + (2 * t + i - 1) * MEL;
          for (uint32_t j = 0; j < 3; ++j) {
            if (2 * x + j == 0 || 2 * x + j - 1 >= MEL) continue;
            const float s = src[2 * x + j - 1];
            const float* w = fe.start.weights + (3 * i + j) * C;
            for (uint32_t k = 0; k < C; ++k) r[k] += s * w[k];
          }
        }
        for (uint32_t k = 0; k < C; ++k) r[k] = FE::activate(r[k]);
      }
    };
    auto serial_reduce = [&](const Reduction& stage, uint32_t columns, uint32_t rows, uint32_t t,
                             auto&& source, float* tmp, float* output) {
      for (uint32_t x = 0; x < columns; ++x) std::copy_n(stage.kernel.bias, C, tmp + x * C);
      for (uint32_t i = 0; i < 3; ++i) {
        if (2 * t + i == 0 || 2 * t + i - 1 >= rows) continue;
        const float* line = source(2 * t + i - 1);
        for (uint32_t x = 0; x < columns; ++x) {
          for (uint32_t j = 0; j < 3; ++j) {
            if (2 * x + j == 0 || 2 * x + j - 1 >= columns * 2) continue;
            const float* src = line + (2 * x + j - 1) * C;
            const float* w = stage.kernel.weights + (3 * i + j) * C;
            for (uint32_t k = 0; k < C; ++k) tmp[x * C + k] += src[k] * w[k];
          }
        }
      }
      stage.project.apply(ref_q, tmp, output, columns);
      for (uint32_t k = 0; k < columns * C; ++k) output[k] = FE::activate(output[k]);
    };
    auto row1 = [&](uint32_t t) {
      auto* dest = a.data() + (t % 3) * 4 * WIDTH * C;
      if (t >= a_pos) {
        serial_first(t, dest);
        a_pos = t + 1;
      }
      return dest;
    };
    auto row2 = [&](uint32_t t) {
      auto* dest = b.data() + (t % 3) * 2 * WIDTH * C;
      if (t >= b_pos) {
        serial_reduce(fe.first, 2 * WIDTH, n1, t, row1, temp1.data(), dest);
        b_pos = t + 1;
      }
      return dest;
    };
    for (uint32_t t = 0; t < n3; t += TILE) {
      const auto count = std::min(TILE, n3 - t);
      for (uint32_t i = 0; i < count; ++i) {
        serial_reduce(fe.second, WIDTH, n2, t + i, row2, temp2.data(), row.data());
        for (uint32_t k = 0; k < C; ++k)
          for (uint32_t x = 0; x < WIDTH; ++x) flat[(i * C + k) * WIDTH + x] = row[x * C + k];
      }
      fe.projection.apply(ref_q, flat.data(), encoded.data() + t * D, count);
    }
    if (scale_input) for (float& x : encoded) x *= std::sqrt(float(D));
    return encoded;
  };

  // 1-frame (n3=1), Mel grain boundaries (n=31,32,33,64,65), Conv2D TILE boundaries
  // (n3=15,16,17,31,32,33), 3s, 10s, and 35s inputs.
  const uint32_t sample_counts[] = {
      400u,
      1280u,
      31u * 160u,
      32u * 160u,
      33u * 160u,
      64u * 160u,
      65u * 160u,
      120u * 160u,
      128u * 160u,
      129u * 160u,
      256u * 160u,
      257u * 160u,
      48000u,
      160000u,
      560000u,
  };
  QuantScratch q;
  for (uint32_t samples : sample_counts) {
    const auto got_mel = fe.mel(pcm.data(), samples);
    const auto ref_mel = serial_mel(samples);
    if (got_mel.size() != ref_mel.size()) return false;
    float mel_diff = 0.f;
    for (size_t i = 0; i < ref_mel.size(); ++i) {
      if (!std::isfinite(got_mel[i])) return false;
      mel_diff = std::max(mel_diff, std::abs(got_mel[i] - ref_mel[i]));
    }
    if (mel_diff > 1e-5f) {
      std::fprintf(stderr, "Conformer mel (MEL=%u, samples=%u) max_diff=%.6g\n",
                   MEL, samples, mel_diff);
      return false;
    }

    const auto got = fe.encode(pcm.data(), samples, q, scale_input);
    const auto ref = serial_encode(samples, got_mel);
    if (got.size() != ref.size()) return false;
    float max_diff = 0.f, peak = 0.f;
    for (size_t i = 0; i < ref.size(); ++i) {
      if (!std::isfinite(got[i])) return false;
      max_diff = std::max(max_diff, std::abs(got[i] - ref[i]));
      peak = std::max(peak, std::abs(ref[i]));
    }
    if (peak <= 0.f || max_diff > 1e-5f) {
      std::fprintf(stderr, "Conformer encode (MEL=%u, smooth=%d, scale=%d, samples=%u) max_diff=%.6g, peak=%.6g\n",
                   MEL, int(smooth), int(scale_input), samples, max_diff, peak);
      return false;
    }
  }
  return true;
}

static bool check_conformer_frontend() {
  std::mt19937 gen(99);
  std::uniform_real_distribution<float> dist(-0.05f, 0.05f);
  std::vector<float> pcm(560000u);
  for (size_t i = 0; i < pcm.size(); ++i) {
    const float t = float(i) / 16000.f;
    const float env = 0.55f + 0.45f * std::sin(2.f * 3.14159265f * 3.f * t);
    pcm[i] = env * (0.2f * std::sin(2.f * 3.14159265f * 440.f * t) +
                    0.1f * std::cos(2.f * 3.14159265f * 1320.f * t)) +
             dist(gen);
  }
  return check_conformer_frontend_case<80, 64, false>(pcm, true) &&
         check_conformer_frontend_case<80, 64, false>(pcm, false) &&
         check_conformer_frontend_case<128, 64, true>(pcm, false);
}

int main(int argc, char** argv) {
  if (!check_dictation_numbers() || !check_english_numbers() || !check_display_format() ||
      !check_ending() || !check_conformer_frontend()) return 1;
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
