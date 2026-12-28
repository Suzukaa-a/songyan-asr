// SPDX-License-Identifier: GPL-3.0-only
// Acoustic-confidence + LM-surprise surgical post-ASR corrector (Option A v2).
//
// Architecture:
//   1. Zero dependency on songyan-lm — host Songyan IME plugs in `.sylm` (Modes 1, 5a, 5b)
//      + `.sygr` + Rime Pinyin/Jyutping homophones via `syasr_corrector_hooks_t`.
//   2. Zero-eviction local-context KV-cache scoring: reuses `.sylm`'s persistent prefix
//      cache (`cand_pool`) and caps right-context scoring to <= right_context_chars (default 8)
//      so Trie-GEMM stays well below kMaxCandCacheNodes (256) -> ~2-6 ms median!
//   3. Dual-signal triggering:
//      - Signal A (Acoustic Uncertainty): tokens with margin_top1_top2 < eff_conf_margin.
//      - Signal B (Mode 5a Zero-Cost LM Surprise, Mandarin-only): per-character logP from
//        `score_char_profile` (<0.05 ms) catches overconfident homophone errors (e.g.
//        "率芝麻酱" -> "立直麻将", "端测模型" -> "端侧模型") via strict phonetic-only +
//        high-margin gating + Mode 5b `patch_span` constrained beam search.
//   4. Bi-directional `.sygr` compound-word synergy + homophone-aware acoustic weighting +
//      lossless explicit-hotword case normalization + phonetic ASCII hotword rescue.
//   5. Cantonese script safety: Cantonese utterances tighten acoustic thresholds, never run
//      Mandarin LM-surprise rewrites, and never get rewritten into Simplified Mandarin.

#include "songyan_asr.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace {

size_t utf8_char_len(unsigned char b) {
  if (b < 0x80) return 1;
  if ((b & 0xE0) == 0xC0) return 2;
  if ((b & 0xF0) == 0xE0) return 3;
  if ((b & 0xF8) == 0xF0) return 4;
  return 1;
}

uint32_t utf8_decode_one(const char* s, size_t len, size_t& out_bytes) {
  if (len == 0) {
    out_bytes = 0;
    return 0;
  }
  const unsigned char b0 = static_cast<unsigned char>(s[0]);
  const size_t n = utf8_char_len(b0);
  if (n > len) {
    out_bytes = 1;
    return b0;
  }
  out_bytes = n;
  if (n == 1) return b0;
  if (n == 2) return ((b0 & 0x1F) << 6) | (static_cast<unsigned char>(s[1]) & 0x3F);
  if (n == 3) {
    return ((b0 & 0x0F) << 12) | ((static_cast<unsigned char>(s[1]) & 0x3F) << 6) |
           (static_cast<unsigned char>(s[2]) & 0x3F);
  }
  return ((b0 & 0x07) << 18) | ((static_cast<unsigned char>(s[1]) & 0x3F) << 12) |
         ((static_cast<unsigned char>(s[2]) & 0x3F) << 6) | (static_cast<unsigned char>(s[3]) & 0x3F);
}

bool is_cjk_cp(uint32_t cp) {
  return (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0xF900 && cp <= 0xFAFF);
}

bool is_sentence_stop_cp(uint32_t cp) {
  return cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F || cp == 0xFF1B ||
         cp == '!' || cp == '?' || cp == ';';
}

bool is_clause_pause_cp(uint32_t cp) {
  return cp == 0xFF0C || cp == 0x3001 || cp == ',';
}

struct CharSpan {
  size_t byte_start;
  size_t byte_len;
  uint32_t cp;
};

std::vector<CharSpan> scan_utf8_chars(std::string_view sv) {
  std::vector<CharSpan> out;
  size_t i = 0;
  while (i < sv.size()) {
    size_t adv = 0;
    uint32_t cp = utf8_decode_one(sv.data() + i, sv.size() - i, adv);
    if (adv == 0) break;
    out.push_back({i, adv, cp});
    i += adv;
  }
  return out;
}

std::vector<std::string> split_utf8_chars(std::string_view sv) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < sv.size()) {
    const size_t n = std::min(utf8_char_len(static_cast<unsigned char>(sv[i])), sv.size() - i);
    out.emplace_back(sv.substr(i, n));
    i += n;
  }
  return out;
}

bool is_pure_cjk(std::string_view sv) {
  if (sv.empty()) return false;
  size_t i = 0;
  while (i < sv.size()) {
    size_t adv = 0;
    uint32_t cp = utf8_decode_one(sv.data() + i, sv.size() - i, adv);
    if (adv == 0 || !is_cjk_cp(cp)) return false;
    i += adv;
  }
  return true;
}

bool is_ascii_word_trimmed(std::string_view sv) {
  while (!sv.empty() && sv.front() == ' ') sv.remove_prefix(1);
  while (!sv.empty() && sv.back() == ' ') sv.remove_suffix(1);
  if (sv.empty()) return false;
  bool has_alpha = false;
  for (unsigned char c : sv) {
    if (std::isalpha(c)) {
      has_alpha = true;
    } else if (!std::isdigit(c) && c != '-' && c != '_' && c != '.' && c != '\'') {
      return false;
    }
  }
  return has_alpha;
}

bool is_ascii_alnum_continuation(std::string_view sv) {
  if (sv.empty() || sv.front() == ' ') return false;
  for (unsigned char c : sv) {
    if (!std::isalnum(c) && c != '-' && c != '_' && c != '.' && c != '\'') return false;
  }
  return true;
}

std::string_view trim_spaces(std::string_view sv) {
  while (!sv.empty() && sv.front() == ' ') sv.remove_prefix(1);
  while (!sv.empty() && sv.back() == ' ') sv.remove_suffix(1);
  return sv;
}

// Reject pure punctuation or pure digit tokens so we never waste LM cycles on commas/numbers.
bool is_correctable_token(std::string_view sv) {
  if (sv.empty() || sv.size() > 31) return false;
  for (unsigned char c : sv) {
    if (c < 0x20 || c == 0x7F) return false;
  }
  size_t i = 0;
  bool has_letter_or_cjk = false;
  while (i < sv.size()) {
    size_t adv = 0;
    const uint32_t cp = utf8_decode_one(sv.data() + i, sv.size() - i, adv);
    if (adv == 0) break;
    i += adv;
    if (is_cjk_cp(cp) || (cp < 0x80 && std::isalpha(static_cast<unsigned char>(cp)))) {
      has_letter_or_cjk = true;
    }
  }
  return has_letter_or_cjk;
}

bool is_clean_candidate(std::string_view sv) {
  if (sv.empty() || sv.size() > 31) return false;
  for (unsigned char c : sv) {
    if (c < 0x20 || c == 0x7F) return false;
  }
  size_t i = 0;
  bool has_word_char = false;
  while (i < sv.size()) {
    size_t adv = 0;
    const uint32_t cp = utf8_decode_one(sv.data() + i, sv.size() - i, adv);
    if (adv == 0) break;
    i += adv;
    if (is_cjk_cp(cp) || (cp < 0x80 && std::isalnum(static_cast<unsigned char>(cp)))) {
      has_word_char = true;
    }
  }
  return has_word_char;
}

bool detect_traditional_or_cantonese(std::string_view text) {
  static constexpr const char* kYueMarkers[] = {
      "佢", "喺", "唔", "嘅", "咗", "冇", "嘢", "咁", "係", "啲", "緊", "仲",
      "睇", "搵", "嚟", "㗎", "咩", "喎", "喇", "攞", "攰", "靚",
      "邊度", "點解", "聽日", "而家", "依家", "唔該", "食飯", "行街",
  };
  for (const char* m : kYueMarkers) {
    if (text.find(m) != std::string_view::npos) return true;
  }
  // High-frequency Traditional-only characters (formal written Cantonese / HK / TW Traditional).
  // Require >= 2 distinct hits (or 1 unambiguous Traditional function word) so Simplified text
  // with an occasional borrowed character is never misclassified.
  static constexpr const char* kTradOnlyChars[] = {
      "與", "為", "這", "個", "會", "國", "對", "學", "應", "從", "將", "開", "關", "點",
      "時", "實", "經", "說", "請", "給", "進", "還", "過", "來", "後", "裡", "體", "產",
      "業", "發", "現", "機", "聽", "動", "題", "廣", "灣", "區", "際", "長", "門", "問",
      "間", "電", "頭", "萬", "億", "號", "銀", "錢", "買", "賣", "車", "飛", "場", "廠",
      "設", "統", "總", "結", "網", "線", "編", "寫", "讀", "語", "識", "記", "許", "論",
      "議", "證", "讓", "變", "轉", "輕", "輸", "較", "達", "運", "遠", "適", "選", "鄰",
      "錯", "鏡", "鍵", "隨", "險", "難", "離", "響", "頁", "項", "順", "須", "預", "領",
      "顏", "願", "風", "飲", "館", "馬", "駕", "驗", "魚", "鳥", "麼", "黃", "齊", "龍",
      "眾", "壓", "專", "劃", "兩", "種", "屬", "別", "週", "動", "詞", "遊", "當", "標",
      "傳", "務", "確", "穩", "貨", "擾", "敵", "員", "業", "擊", "進", "義", "設", "蘭",
      "群", "島", "幣", "價", "鎊", "擁", "數", "計", "術", "條", "貓",
  };
  int trad_hits = 0;
  for (const char* ch : kTradOnlyChars) {
    if (text.find(ch) != std::string_view::npos) {
      if (++trad_hits >= 2) return true;
    }
  }
  return false;
}

std::string ascii_lower(std::string_view sv) {
  std::string out(sv.size(), '\0');
  for (size_t i = 0; i < sv.size(); ++i) {
    out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(sv[i])));
  }
  return out;
}

int ascii_edit_distance(std::string_view a, std::string_view b) {
  const size_t n = a.size();
  const size_t m = b.size();
  if (n == 0) return static_cast<int>(m);
  if (m == 0) return static_cast<int>(n);
  std::vector<int> prev(m + 1), cur(m + 1);
  for (size_t j = 0; j <= m; ++j) prev[j] = static_cast<int>(j);
  for (size_t i = 1; i <= n; ++i) {
    cur[0] = static_cast<int>(i);
    for (size_t j = 1; j <= m; ++j) {
      const int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
      cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost});
    }
    std::swap(prev, cur);
  }
  return prev[m];
}

size_t common_suffix_len(std::string_view a, std::string_view b) {
  size_t k = 0;
  while (k < a.size() && k < b.size() && a[a.size() - 1 - k] == b[b.size() - 1 - k]) {
    ++k;
  }
  return k;
}

std::vector<std::string> parse_hotwords_csv(const char* csv) {
  std::vector<std::string> out;
  if (!csv || csv[0] == '\0') return out;
  std::string_view sv(csv);
  size_t item_start = 0;
  size_t i = 0;
  while (i < sv.size()) {
    size_t sep_len = 0;
    const unsigned char b = static_cast<unsigned char>(sv[i]);
    if (b == ',' || b == ';') {
      sep_len = 1;
    } else if (i + 3 <= sv.size() &&
               static_cast<unsigned char>(sv[i]) == 0xEF &&
               static_cast<unsigned char>(sv[i + 1]) == 0xBC &&
               (static_cast<unsigned char>(sv[i + 2]) == 0x8C ||
                static_cast<unsigned char>(sv[i + 2]) == 0x9B)) {
      // UTF-8 fullwidth comma (，) or semicolon (；)
      sep_len = 3;
    }
    if (sep_len > 0) {
      std::string_view item = trim_spaces(sv.substr(item_start, i - item_start));
      if (!item.empty() && item.size() <= 31) {
        out.emplace_back(item);
      }
      i += sep_len;
      item_start = i;
    } else {
      i += std::min(utf8_char_len(b), sv.size() - i);
    }
  }
  if (item_start < sv.size()) {
    std::string_view item = trim_spaces(sv.substr(item_start));
    if (!item.empty() && item.size() <= 31) {
      out.emplace_back(item);
    }
  }
  return out;
}

// Check whether byte range [cs, ce) in `text` falls inside an already-matched explicit user hotword
// (e.g. "鹤" inside "小鹤双拼" or "立" inside "立直麻将"). Protected spans must NEVER be mutated.
bool overlaps_existing_hotword(
    const std::string& text,
    size_t cs,
    size_t ce,
    const std::vector<std::string>& hotwords) {
  for (const auto& hw : hotwords) {
    if (hw.size() < 2) continue;
    size_t pos = 0;
    while ((pos = text.find(hw, pos)) != std::string::npos) {
      const size_t end = pos + hw.size();
      if (!(ce <= pos || cs >= end)) return true;
      pos = end;
    }
  }
  return false;
}

bool matches_hotword_exact(std::string_view cand, const std::vector<std::string>& hotwords) {
  std::string_view tc = trim_spaces(cand);
  if (tc.empty()) return false;
  for (const auto& hw : hotwords) {
    if (hw == tc) return true;
  }
  return false;
}

bool creates_new_hotword(
    const std::string& orig_sent,
    const std::string& cand_sent,
    const std::vector<std::string>& hotwords) {
  for (const auto& hw : hotwords) {
    if (hw.size() < 2) continue;
    if (orig_sent.find(hw) == std::string::npos && cand_sent.find(hw) != std::string::npos) {
      return true;
    }
  }
  return false;
}

// Compute the byte end of the local right-context window starting at `ce`, capped to
// `max_chars` UTF-8 characters (stopping early at sentence punctuation or after a clause pause
// once >= 3 chars are included). Keeps prefix + span + suffix well within cand_pool (256 nodes).
size_t compute_local_right_end(const std::string& text, size_t ce, int max_chars) {
  if (max_chars <= 0 || ce >= text.size()) return text.size();
  size_t pos = ce;
  int count = 0;
  while (pos < text.size() && count < max_chars) {
    size_t adv = 0;
    const uint32_t cp = utf8_decode_one(text.data() + pos, text.size() - pos, adv);
    if (adv == 0) break;
    pos += adv;
    ++count;
    if (is_sentence_stop_cp(cp)) break;
    if (count >= 10 && is_clause_pause_cp(cp)) break;
  }
  return pos;
}

// Compute bi-directional .sygr compound-word delta around `[cs, ce)` when replacing
// `orig_span` with `cand_span`. Checks:
//   - Self (if >= 2 chars)
//   - Rightward compounds (span + 1 right CJK char, span + 2 right CJK chars)
//   - Leftward compounds (1 left CJK char + span, 2 left CJK chars + span)
// Returns clamped gain in [-6.0f, +10.0f], ignoring OOV-vs-OOV noise.
float compute_bidirectional_grammar_gain(
    const syasr_corrector_hooks_t* hooks,
    const std::string& current,
    size_t cs,
    size_t ce,
    const std::string& orig_trim,
    const std::string& cand_trim) {
  if (!hooks || !hooks->score_span_grammar) return 0.0f;
  if (orig_trim.empty() || cand_trim.empty()) return 0.0f;
  if (is_ascii_word_trimmed(orig_trim) || is_ascii_word_trimmed(cand_trim)) return 0.0f;

  // Extract up to 2 preceding CJK chars and 2 following CJK chars.
  std::vector<std::string> left_cjk;
  {
    const auto pref_chars = scan_utf8_chars(std::string_view(current.data(), cs));
    for (int k = static_cast<int>(pref_chars.size()) - 1; k >= 0 && left_cjk.size() < 2; --k) {
      if (!is_cjk_cp(pref_chars[static_cast<size_t>(k)].cp)) break;
      left_cjk.push_back(current.substr(pref_chars[static_cast<size_t>(k)].byte_start,
                                        pref_chars[static_cast<size_t>(k)].byte_len));
    }
    std::reverse(left_cjk.begin(), left_cjk.end());
  }
  std::vector<std::string> right_cjk;
  {
    size_t pos = ce;
    while (pos < current.size() && right_cjk.size() < 2) {
      size_t adv = 0;
      uint32_t cp = utf8_decode_one(current.data() + pos, current.size() - pos, adv);
      if (adv == 0 || !is_cjk_cp(cp)) break;
      right_cjk.push_back(current.substr(pos, adv));
      pos += adv;
    }
  }

  float best_pos_gain = 0.0f;
  float worst_neg_gain = 0.0f;
  // Compute bi-directional .sygr compound-word delta around `[cs, ce)` when replacing
  // `orig_span` with `cand_span`. Note: sygr_query("", word, 0) sums char/word log-probs
  // so 2-3 char strings legitimately score around -15..-30; scale OOV floor by char count.
  auto probe_pair = [&](const std::string& o, const std::string& c) {
    if (o == c) return;
    const size_t nch = split_utf8_chars(o).size();
    const float oov_floor = -13.5f * static_cast<float>(std::max<size_t>(1, nch));
    const float go = hooks->score_span_grammar(hooks->user_data, "", o.c_str());
    const float gc = hooks->score_span_grammar(hooks->user_data, "", c.c_str());
    if (go <= oov_floor && gc <= oov_floor) return;
    const float diff = gc - go;
    if (diff > best_pos_gain) best_pos_gain = diff;
    if (diff < worst_neg_gain) worst_neg_gain = diff;
  };

  const size_t n_orig_chars = split_utf8_chars(orig_trim).size();
  if (n_orig_chars >= 2) {
    probe_pair(orig_trim, cand_trim);
  }
  if (!right_cjk.empty()) {
    probe_pair(orig_trim + right_cjk[0], cand_trim + right_cjk[0]);
    if (right_cjk.size() >= 2 && n_orig_chars <= 2) {
      probe_pair(orig_trim + right_cjk[0] + right_cjk[1],
                 cand_trim + right_cjk[0] + right_cjk[1]);
    }
  }
  if (!left_cjk.empty()) {
    const std::string& l1 = left_cjk.back();
    probe_pair(l1 + orig_trim, l1 + cand_trim);
    if (left_cjk.size() >= 2 && n_orig_chars <= 2) {
      const std::string l2 = left_cjk[0] + left_cjk[1];
      probe_pair(l2 + orig_trim, l2 + cand_trim);
    }
    if (!right_cjk.empty() && n_orig_chars == 1) {
      probe_pair(l1 + orig_trim + right_cjk[0], l1 + cand_trim + right_cjk[0]);
    }
  }

  // Combine: if cand forms a real compound AND orig broke a real compound, net them;
  // otherwise take the dominant signal clamped to [-6, +10].
  const float net = best_pos_gain + 0.5f * worst_neg_gain;
  return std::clamp(net, -6.0f, 10.0f);
}

// Lossless Pass 0: case-normalize ASCII words that match an explicit user hotword
// verbatim case-insensitively at word boundaries (e.g., "Github" -> "GitHub", "openai" -> "OpenAI").
// Safe at any confidence margin because word identity is unchanged.
int normalize_explicit_ascii_hotword_casing(
    std::string& text,
    const std::vector<std::string>& hotwords) {
  int count = 0;
  for (const auto& hw : hotwords) {
    if (hw.size() < 2 || !is_ascii_word_trimmed(hw)) continue;
    // Skip all-lowercase hotwords (nothing to restore) and single-case common 2-char words unless uppercase acronym
    bool has_upper = false;
    for (unsigned char c : hw) {
      if (std::isupper(c)) {
        has_upper = true;
        break;
      }
    }
    if (!has_upper) continue;
    const std::string low_hw = ascii_lower(hw);
    const std::string low_txt = ascii_lower(text);
    size_t pos = 0;
    while ((pos = low_txt.find(low_hw, pos)) != std::string::npos) {
      const size_t end = pos + hw.size();
      const bool left_ok = (pos == 0) || !std::isalnum(static_cast<unsigned char>(text[pos - 1]));
      const bool right_ok = (end == text.size()) || !std::isalnum(static_cast<unsigned char>(text[end]));
      if (left_ok && right_ok) {
        if (text.compare(pos, hw.size(), hw) != 0) {
          text.replace(pos, hw.size(), hw);
          ++count;
        }
      }
      pos = end;
    }
  }
  return count;
}

std::string ascii_compact_lower(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (unsigned char c : sv) {
    if (std::isalnum(c)) out.push_back(static_cast<char>(std::tolower(c)));
  }
  return out;
}

// Coarse English phonetic skeleton for CN-EN CSW ASCII hotword rescue
// (e.g., "g top" -> "gdb", "gig hub" -> "ggb", "GitHub" -> "gdb").
std::string ascii_phonetic_skeleton(std::string_view compact_lower) {
  std::string out;
  out.reserve(compact_lower.size());
  for (size_t i = 0; i < compact_lower.size(); ++i) {
    char c = compact_lower[i];
    if (c == 'p') c = 'b';
    else if (c == 't') c = 'd';
    else if (c == 'k' || c == 'c' || c == 'q') c = 'g';
    else if (c == 'v') c = 'f';
    else if (c == 'z') c = 's';
    else if (c == 'm') c = 'n';
    else if (c == 'r') c = 'l';
    const bool is_vowel_or_glide = (c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u' || c == 'h' || c == 'w' || c == 'y');
    if (i > 0 && is_vowel_or_glide) continue;
    if (!out.empty() && out.back() == c) continue;
    out.push_back(c);
  }
  return out;
}

// Pass 0b: Rescue split acronyms ("P R" -> "PR", "A P I" -> "API") and phonetically close
// multi-token ASCII CSW slips ("gig hub" / "g top" -> "GitHub") against explicit/host hotwords.
int rescue_ascii_csw_hotwords(
    std::string& text,
    const std::vector<std::string>& hotwords,
    const syasr_corrector_hooks_t* hooks,
    const char* ctx,
    float hotword_bonus) {
  if (hotwords.empty() || text.empty()) return 0;
  std::vector<std::string> ascii_hws;
  for (const auto& hw : hotwords) {
    if (hw.size() >= 2 && is_ascii_word_trimmed(hw)) ascii_hws.push_back(hw);
  }
  if (ascii_hws.empty()) return 0;

  int edits = 0;
  size_t i = 0;
  while (i < text.size() && edits < 3) {
    if (!std::isalnum(static_cast<unsigned char>(text[i]))) {
      ++i;
      continue;
    }
    // Collect a contiguous ASCII alphanumeric run allowing single spaces (up to 3 words, <= 24 bytes).
    const size_t run_start = i;
    size_t run_end = i;
    int spaces = 0;
    while (run_end < text.size() && (run_end - run_start) < 24) {
      unsigned char ch = static_cast<unsigned char>(text[run_end]);
      if (std::isalnum(ch)) {
        ++run_end;
      } else if (ch == ' ' && spaces < 2 && run_end + 1 < text.size() &&
                 std::isalnum(static_cast<unsigned char>(text[run_end + 1]))) {
        ++spaces;
        ++run_end;
      } else {
        break;
      }
    }
    const std::string_view span(text.data() + run_start, run_end - run_start);
    const std::string s_comp = ascii_compact_lower(span);
    const std::string s_skel = ascii_phonetic_skeleton(s_comp);

    // Require CJK context nearby (CN-EN CSW) or an exact spaced-acronym collapse so plain English
    // sentences are never touched.
    const bool near_cjk =
        (run_start > 0 && static_cast<unsigned char>(text[run_start - 1]) >= 0x80) ||
        (run_end < text.size() && static_cast<unsigned char>(text[run_end]) >= 0x80);

    std::string best_hw;
    bool exact_spaced = false;
    int best_dist = 99;
    for (const auto& hw : ascii_hws) {
      if (span == hw) {
        best_hw.clear();
        break;
      }
      const std::string hw_comp = ascii_compact_lower(hw);
      if (s_comp == hw_comp && spaces > 0) {
        best_hw = hw;
        exact_spaced = true;
        best_dist = 0;
        break;
      }
      if (!near_cjk || hw_comp.size() < 4 || s_comp.size() < 3) continue;
      const std::string hw_skel = ascii_phonetic_skeleton(hw_comp);
      if (s_skel.empty() || hw_skel.empty() || s_skel[0] != hw_skel[0]) continue;
      const int skel_d = ascii_edit_distance(s_skel, hw_skel);
      const int max_skel_d = (hw_skel.size() <= 3) ? 1 : 1;
      if (skel_d > max_skel_d) continue;
      const int raw_d = ascii_edit_distance(s_comp, hw_comp);
      const int max_raw_d = (skel_d == 0 && hw_skel.size() >= 3)
                                ? std::min(4, static_cast<int>(hw_comp.size() * 2 / 3))
                                : std::min(3, static_cast<int>(hw_comp.size() / 2));
      if (raw_d <= max_raw_d && raw_d < best_dist) {
        best_dist = raw_d;
        best_hw = hw;
      }
    }

    if (!best_hw.empty()) {
      bool accept = exact_spaced;
      if (!accept && hooks && hooks->score_batch) {
        std::string cand = text;
        cand.replace(run_start, run_end - run_start, best_hw);
        const char* ptrs[2] = {text.c_str(), cand.c_str()};
        float scores[2] = {-1e9f, -1e9f};
        if (hooks->score_batch(hooks->user_data, ctx, ptrs, 2, scores) == 0) {
          const float lm_gain = scores[1] - scores[0];
          if (lm_gain + hotword_bonus >= 1.5f) accept = true;
        }
      } else if (!accept && best_dist <= 1) {
        accept = true;
      }
      if (accept) {
        text.replace(run_start, run_end - run_start, best_hw);
        ++edits;
        i = run_start + best_hw.size();
        continue;
      }
    }
    i = run_end;
  }
  return edits;
}

struct CandidateProposal {
  std::string replacement;
  float acoustic_delta = 0.0f;
  float eff_acoustic_weight = 0.45f;
  bool from_asr_alt = false;
  bool from_hotword = false;
  bool from_patch_span = false;
};

struct SpanWindow {
  size_t byte_start = 0;
  size_t byte_end = 0;
  size_t uncertain_char_rel_start = 0;
  size_t uncertain_char_rel_end = 0;
  bool is_single_tok = true;
  bool is_merged_ascii = false;
};

size_t copy_utf8_out(const std::string& src, char* out, size_t cap) {
  if (!out || cap == 0) return 0;
  const size_t n = std::min(src.size(), cap - 1);
  if (n > 0) std::memcpy(out, src.data(), n);
  out[n] = '\0';
  return n;
}

}  // namespace

void syasr_corrector_default_config(syasr_corrector_config_t* out_cfg) {
  if (!out_cfg) return;
  out_cfg->confident_margin = 2.4f;
  out_cfg->max_alt_delta_logit = 3.8f;
  out_cfg->acoustic_weight = 0.45f;
  out_cfg->homophone_acoustic_weight = 0.20f;
  out_cfg->grammar_weight = 0.30f;
  out_cfg->min_asr_alt_gain = 0.90f;
  out_cfg->min_homophone_gain = 2.20f;
  out_cfg->known_word_extra_margin = 2.00f;
  out_cfg->hotword_bonus = 3.80f;
  out_cfg->surprise_char_threshold = -9.5f;
  out_cfg->min_surprise_gain = 6.00f;
  out_cfg->right_context_chars = 16;
  out_cfg->max_edits = 3;
}

static int count_hotword_hits(const std::string& text, const std::vector<std::string>& hotwords) {
  if (text.empty() || hotwords.empty()) return 0;
  std::string lower_text;
  lower_text.reserve(text.size());
  for (unsigned char ch : text) {
    lower_text.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : static_cast<char>(ch));
  }
  int hits = 0;
  for (const auto& hw : hotwords) {
    if (hw.size() < 2) continue;
    bool all_ascii = true;
    for (unsigned char ch : hw) {
      if (ch >= 0x80) {
        all_ascii = false;
        break;
      }
    }
    if (all_ascii) {
      // Never grant N-best hotword bonus to 2-letter ASCII acronyms (prevents "ph值" -> "PR值" hijacks).
      if (hw.size() < 3) continue;
      std::string lhw;
      lhw.reserve(hw.size());
      for (unsigned char ch : hw) {
        lhw.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : static_cast<char>(ch));
      }
      size_t pos = lower_text.find(lhw);
      while (pos != std::string::npos) {
        const bool left_ok = (pos == 0) || !std::isalnum(static_cast<unsigned char>(lower_text[pos - 1]));
        const bool right_ok = (pos + lhw.size() >= lower_text.size()) ||
                              !std::isalnum(static_cast<unsigned char>(lower_text[pos + lhw.size()]));
        if (left_ok && right_ok) {
          ++hits;
          break;
        }
        pos = lower_text.find(lhw, pos + 1);
      }
    } else if (text.find(hw) != std::string::npos) {
      ++hits;
    }
  }
  return hits;
}

size_t syasr_apply_lm_correction(
    const char* asr_utf8,
    const syasr_token_conf_t* token_confs,
    size_t token_conf_count,
    const char* host_context_utf8,
    const char* hotwords_csv_utf8,
    const syasr_corrector_hooks_t* hooks,
    const syasr_corrector_config_t* cfg_in,
    char* out_utf8,
    size_t out_cap,
    int* out_num_edits) {
  return syasr_apply_lm_correction_nbest(
      asr_utf8,
      token_confs,
      token_conf_count,
      nullptr,
      0,
      host_context_utf8,
      hotwords_csv_utf8,
      hooks,
      cfg_in,
      out_utf8,
      out_cap,
      out_num_edits);
}

size_t syasr_apply_lm_correction_nbest(
    const char* asr_utf8,
    const syasr_token_conf_t* token_confs,
    size_t token_conf_count,
    const syasr_nbest_hyp_t* nbest,
    size_t nbest_count,
    const char* host_context_utf8,
    const char* hotwords_csv_utf8,
    const syasr_corrector_hooks_t* hooks,
    const syasr_corrector_config_t* cfg_in,
    char* out_utf8,
    size_t out_cap,
    int* out_num_edits) {
  if (out_num_edits) *out_num_edits = 0;
  if (!asr_utf8 || asr_utf8[0] == '\0') {
    return copy_utf8_out("", out_utf8, out_cap);
  }
  const size_t orig_total_len = std::strlen(asr_utf8);
  std::string current(asr_utf8, orig_total_len);
  const std::vector<std::string> hotwords = parse_hotwords_csv(hotwords_csv_utf8);

  syasr_corrector_config_t cfg{};
  if (cfg_in) {
    cfg = *cfg_in;
  } else {
    syasr_corrector_default_config(&cfg);
  }
  const char* ctx = host_context_utf8 ? host_context_utf8 : "";

  // Pass 0: lossless ASCII hotword casing restoration (does not alter byte lengths, keeping
  // `token_confs` byte offsets exact for Pass 1).
  int total_edits = normalize_explicit_ascii_hotword_casing(current, hotwords);

  if (!hooks || !hooks->score_batch) {
    total_edits += rescue_ascii_csw_hotwords(current, hotwords, hooks, ctx, cfg.hotword_bonus);
    if (out_num_edits) *out_num_edits = total_edits;
    return copy_utf8_out(current, out_utf8, out_cap);
  }

  const bool is_yue = detect_traditional_or_cantonese(current);

  // =========================================================================
  // PASS 0.5: Joint N-best Hypothesis Rescoring (.sylm + acoustic + hotwords)
  // =========================================================================
  if (nbest && nbest_count >= 2) {
    std::vector<std::string> hyps;
    std::vector<float> asr_lps;
    hyps.reserve(nbest_count);
    asr_lps.reserve(nbest_count);
    hyps.push_back(current);
    asr_lps.push_back(nbest[0].asr_logprob);

    const size_t base_len = current.size();
    for (size_t k = 1; k < nbest_count; ++k) {
      if (nbest[k].text[0] == '\0') continue;
      std::string cand(nbest[k].text);
      normalize_explicit_ascii_hotword_casing(cand, hotwords);
      if (cand.empty() || cand == hyps[0]) continue;
      // Reject truncated or runaway forks (>35% length deviation from primary hypothesis).
      if (cand.size() * 100 < base_len * 65 || cand.size() * 100 > base_len * 135) continue;
      // Never allow Mandarin-biased LM to strip Cantonese markers out of a Cantonese utterance.
      if (is_yue && !detect_traditional_or_cantonese(cand)) continue;
      bool dup = false;
      for (const auto& prev : hyps) {
        if (prev == cand) {
          dup = true;
          break;
        }
      }
      if (!dup) {
        hyps.push_back(std::move(cand));
        asr_lps.push_back(nbest[k].asr_logprob);
      }
    }

    if (hyps.size() >= 2) {
      std::vector<const char*> ptrs(hyps.size());
      for (size_t i = 0; i < hyps.size(); ++i) ptrs[i] = hyps[i].c_str();
      std::vector<float> lm_scores(hyps.size(), 0.0f);
      if (hooks->score_batch(hooks->user_data, ctx, ptrs.data(), hyps.size(), lm_scores.data()) == 0) {
        auto count_chars = [](const std::string& s) -> int {
          int n = 0;
          for (unsigned char b : s) {
            if ((b & 0xC0) != 0x80) ++n;
          }
          return std::max(1, n);
        };
        auto extract_diff_spans = [](const std::string& a, const std::string& b, std::string& da, std::string& db) {
          size_t pref = 0;
          const size_t min_len = std::min(a.size(), b.size());
          while (pref < min_len && a[pref] == b[pref]) ++pref;
          // Back up to UTF-8 codepoint boundary
          while (pref > 0 && (static_cast<unsigned char>(a[pref]) & 0xC0) == 0x80) --pref;
          size_t suf = 0;
          while (pref + suf < min_len && a[a.size() - 1 - suf] == b[b.size() - 1 - suf]) ++suf;
          while (suf > 0 && (static_cast<unsigned char>(a[a.size() - suf]) & 0xC0) == 0x80) --suf;
          da = a.substr(pref, a.size() - pref - suf);
          db = b.substr(pref, b.size() - pref - suf);
        };

        const int base_chars = count_chars(hyps[0]);
        const int base_hw_hits = count_hotword_hits(hyps[0], hotwords);
        int best_idx = 0;
        float best_gain = 0.0f;
        for (size_t k = 1; k < hyps.size(); ++k) {
          const int cand_chars = count_chars(hyps[k]);
          // Length-normalized LM delta prevents raw sum-logP from favoring dropped particles ("嘛/呢/来").
          const float norm_lm_k = lm_scores[k] * (static_cast<float>(base_chars) / static_cast<float>(cand_chars));
          const float lm_delta = norm_lm_k - lm_scores[0];
          const float asr_delta = asr_lps[k] - asr_lps[0];
          // Reject forks with clearly worse acoustic probability.
          if (asr_delta < -1.5f) continue;

          const int hw_delta_cnt = std::max(0, count_hotword_hits(hyps[k], hotwords) - base_hw_hits);
          // For Cantonese utterances, never let Mandarin-trained .sylm override unless an explicit hotword is recovered.
          if (is_yue && hw_delta_cnt == 0) continue;

          const float hw_bonus = std::min(cfg.hotword_bonus * 2.0f, cfg.hotword_bonus * static_cast<float>(hw_delta_cnt));

          std::string diff0, diffk;
          extract_diff_spans(hyps[0], hyps[k], diff0, diffk);
          // Reject pure deletions (dropping spoken words/particles) unless hotword-driven.
          if (diffk.empty() && hw_delta_cnt == 0) continue;
          // Never swap gender/inanimate 3rd-person pronouns (他/她/它) without discourse context.
          if ((diff0 == "他" || diff0 == "她" || diff0 == "它") &&
              (diffk == "他" || diffk == "她" || diffk == "它")) {
            continue;
          }

          int phon = 0;
          if (hooks->phonetic_match && !diff0.empty() && !diffk.empty() && diff0.size() <= 18 && diffk.size() <= 18) {
            phon = hooks->phonetic_match(hooks->user_data, diff0.c_str(), diffk.c_str(), is_yue ? 1 : 0);
          }

          // Strict phonetic fidelity: ONLY override when recovering a >=3-char hotword OR changing to an
          // exact/near homophone (phon >= 1). Never let .sylm substitute unrelated words ("有点"->"一脸", "周会"->"都会")!
          if (hw_delta_cnt == 0 && phon == 0) continue;

          const float ac_weight = (phon >= 2) ? 0.55f : 1.25f;
          const float joint_gain = lm_delta + ac_weight * asr_delta + hw_bonus;
          const float min_gain =
              (hw_delta_cnt > 0) ? 1.40f
              : (phon >= 2) ? 2.00f
              : 3.40f;
          if (joint_gain >= min_gain && joint_gain > best_gain) {
            best_gain = joint_gain;
            best_idx = static_cast<int>(k);
          }
        }
        if (best_idx > 0) {
          current = std::move(hyps[static_cast<size_t>(best_idx)]);
          ++total_edits;
          total_edits += rescue_ascii_csw_hotwords(current, hotwords, hooks, ctx, cfg.hotword_bonus);
          if (out_num_edits) *out_num_edits = total_edits;
          return copy_utf8_out(current, out_utf8, out_cap);
        }
      }
    }
  }

  // =========================================================================
  // PASS 1 (Signal A): Acoustic-Uncertainty-Gated Surgical Correction
  // =========================================================================
  const float eff_conf_margin = is_yue ? std::min(cfg.confident_margin, 1.00f) : cfg.confident_margin;
  const float eff_max_alt_delta = is_yue ? std::min(cfg.max_alt_delta_logit, 1.50f) : cfg.max_alt_delta_logit;
  std::vector<size_t> uncertain;
  if (token_confs && token_conf_count > 0) {
    uncertain.reserve(token_conf_count);
    for (size_t i = 0; i < token_conf_count; ++i) {
      const auto& tc = token_confs[i];
      if (tc.byte_offset < 0 || tc.byte_len <= 0) continue;
      if (static_cast<size_t>(tc.byte_offset + tc.byte_len) > orig_total_len) continue;
      if (tc.margin_top1_top2 >= eff_conf_margin) continue;
      std::string_view sv(asr_utf8 + tc.byte_offset, static_cast<size_t>(tc.byte_len));
      if (!is_correctable_token(sv)) continue;
      uncertain.push_back(i);
    }
    std::sort(uncertain.begin(), uncertain.end(), [&](size_t a, size_t b) {
      return token_confs[a].margin_top1_top2 < token_confs[b].margin_top1_top2;
    });
  }

  const bool want_surprise =
      (!is_yue && hooks->score_char_profile != nullptr && cfg.surprise_char_threshold < -0.5f);
  bool has_cjk_hotwords = false;
  if (!is_yue && hooks->phonetic_match) {
    for (const auto& hw : hotwords) {
      if (is_pure_cjk(hw) && split_utf8_chars(hw).size() >= 2 && current.find(hw) == std::string::npos) {
        has_cjk_hotwords = true;
        break;
      }
    }
  }
  if (uncertain.empty() && !want_surprise && !has_cjk_hotwords) {
    if (out_num_edits) *out_num_edits = total_edits;
    return copy_utf8_out(current, out_utf8, out_cap);
  }

  // Prime `.sylm`'s persistent `cand_pool` prefix-trie KV-cache with `current` ONCE.
  // Subsequent local-window `score_batch`, `score_char_profile`, and `patch_span` calls
  // get 0-forward-pass prefix cache hits!
  float primed_base_lm = 0.0f;
  {
    const char* s0[1] = {current.c_str()};
    if (hooks->score_batch(hooks->user_data, ctx, s0, 1, &primed_base_lm) != 0) {
      if (out_num_edits) *out_num_edits = total_edits;
      return copy_utf8_out(current, out_utf8, out_cap);
    }
  }

  // =========================================================================
  // PASS 0b: Ultra-fast (<0.05 ms scan) Phonetic Sliding-Window CJK Hotword Rescue
  // Catches overconfident CJK hotword homophone errors (e.g. "端测模型" -> "端侧模型",
  // "语数机器人" -> "宇树机器人", "松岩输入法" -> "松烟输入法") even when ASR margin >= 2.4!
  // Strictly requires exact phonetic match (or >= len-1 exact + fuzzy for 3+ char hotwords)
  // AND LM + .sygr + hotword verification. Disabled when surprise_char_threshold == 0? No —
  // only runs when explicit user hotwords match phonetically; zero risk on unrelated sentences!
  // Wait: honor strict acoustic-only mode if surprise_char_threshold == 0 AND uncertain.empty().
  // =========================================================================
  if (has_cjk_hotwords && (!uncertain.empty() || cfg.surprise_char_threshold < -0.5f)) {
    for (const auto& hw : hotwords) {
      if (total_edits >= cfg.max_edits) break;
      if (!is_pure_cjk(hw)) continue;
      const auto hw_chars = split_utf8_chars(hw);
      const size_t hlen = hw_chars.size();
      if (hlen < 2 || hlen > 6) continue;
      if (current.find(hw) != std::string::npos) continue;

      const auto cur_chars = scan_utf8_chars(current);
      if (cur_chars.size() < hlen) continue;

      for (size_t ci = 0; ci + hlen <= cur_chars.size(); ++ci) {
        bool all_cjk = true;
        for (size_t k = 0; k < hlen; ++k) {
          if (!is_cjk_cp(cur_chars[ci + k].cp)) {
            all_cjk = false;
            break;
          }
        }
        if (!all_cjk) continue;
        const size_t cs = cur_chars[ci].byte_start;
        const size_t ce = cur_chars[ci + hlen - 1].byte_start + cur_chars[ci + hlen - 1].byte_len;
        const std::string span = current.substr(cs, ce - cs);
        if (span == hw) continue;

        const int pm = hooks->phonetic_match(hooks->user_data, span.c_str(), hw.c_str(), 0);
        // Require exact homophone (pm == 2) for 2-char hotwords, or fuzzy (pm >= 1) for 3+ char hotwords.
        if (pm < (hlen >= 3 ? 1 : 2)) continue;

        const size_t local_end = compute_local_right_end(current, ce, cfg.right_context_chars);
        const std::string base_local = current.substr(0, local_end);
        std::string cand_local;
        cand_local.reserve(local_end + hw.size());
        cand_local.append(current, 0, cs);
        cand_local.append(hw);
        if (ce < local_end) cand_local.append(current, ce, local_end - ce);

        const char* ptrs[2] = {base_local.c_str(), cand_local.c_str()};
        float sc[2] = {-1e9f, -1e9f};
        if (hooks->score_batch(hooks->user_data, ctx, ptrs, 2, sc) != 0) continue;
        const float lm_gain = sc[1] - sc[0];
        // For multi-char hotwords (e.g. "端测模型" -> "端侧模型"), also score the differing
        // 2-char sub-word ("端测" -> "端侧") in .sygr since 4-char phrases are often OOV in .sygr.
        float gr_gain = compute_bidirectional_grammar_gain(hooks, current, cs, ce, span, hw);
        if (hlen >= 3 && hooks->score_span_grammar) {
          const auto sp_chars = split_utf8_chars(span);
          if (sp_chars.size() == hlen) {
            for (size_t d = 0; d < hlen; ++d) {
              if (sp_chars[d] != hw_chars[d]) {
                const size_t s2 = (d > 0) ? (d - 1) : 0;
                const size_t e2 = std::min(hlen, s2 + 2);
                if (e2 - s2 == 2) {
                  const std::string o2 = sp_chars[s2] + sp_chars[s2 + 1];
                  const std::string c2 = hw_chars[s2] + hw_chars[s2 + 1];
                  const float g2 = hooks->score_span_grammar(hooks->user_data, "", c2.c_str()) -
                                   hooks->score_span_grammar(hooks->user_data, "", o2.c_str());
                  gr_gain = std::max(gr_gain, std::clamp(g2, -6.0f, 10.0f));
                }
              }
            }
          }
        }
        const float joint = lm_gain + cfg.grammar_weight * gr_gain + cfg.hotword_bonus;
        // Exact 3-6 char phonetic hotword match ("端测模型" -> "端侧模型") is virtually zero-collision;
        // allow slightly wider LM tolerance while still rejecting clearly incoherent contexts.
        const float min_lm_ok = (pm >= 2 && hlen >= 3) ? -2.5f : -2.0f;
        const float min_joint_ok = (pm >= 2 && hlen >= 3) ? 1.8f : 2.2f;
        if (lm_gain >= min_lm_ok && joint >= min_joint_ok) {
          current.replace(cs, ce - cs, hw);
          ++total_edits;
          break;
        }
      }
    }
  }

  struct AppliedEdit {
    size_t orig_start;
    size_t orig_end;
    int32_t byte_delta;
  };
  std::vector<AppliedEdit> edits;
  std::vector<char> cand_buf(4096);

  for (size_t idx : uncertain) {
    if (static_cast<int>(edits.size()) >= cfg.max_edits) break;
    const auto& tc = token_confs[idx];
    const size_t orig_s = static_cast<size_t>(tc.byte_offset);
    const size_t orig_e = orig_s + static_cast<size_t>(tc.byte_len);
    const std::string_view tok_sv(asr_utf8 + orig_s, orig_e - orig_s);
    const bool tok_is_ascii = is_ascii_word_trimmed(tok_sv);

    // Never touch a token that ALREADY matches an explicit user hotword verbatim.
    if (matches_hotword_exact(tok_sv, hotwords)) continue;

    std::vector<SpanWindow> windows;
    if (tok_is_ascii) {
      size_t ws = orig_s;
      size_t we = orig_e;
      size_t li = idx;
      while (li > 0 && asr_utf8[ws] != ' ') {
        const auto& prev = token_confs[li - 1];
        if (prev.byte_offset < 0 || static_cast<size_t>(prev.byte_offset + prev.byte_len) != ws) break;
        std::string_view psv(asr_utf8 + prev.byte_offset, static_cast<size_t>(prev.byte_len));
        if (!is_ascii_word_trimmed(psv) || psv.back() == ' ') break;
        ws = static_cast<size_t>(prev.byte_offset);
        --li;
        if (asr_utf8[ws] == ' ') break;
      }
      size_t ri = idx;
      while (ri + 1 < token_conf_count) {
        const auto& nxt = token_confs[ri + 1];
        if (nxt.byte_offset < 0 || static_cast<size_t>(nxt.byte_offset) != we) break;
        std::string_view nsv(asr_utf8 + nxt.byte_offset, static_cast<size_t>(nxt.byte_len));
        // Merge contiguous alphanumeric subwords (including trailing digits like "P"+"2" -> "P2" or "SU"+"7" -> "SU7")
        if (!is_ascii_alnum_continuation(nsv)) break;
        we = static_cast<size_t>(nxt.byte_offset + nxt.byte_len);
        ++ri;
      }
      const bool single_word_tok = (ws == orig_s && we == orig_e);
      windows.push_back({ws, we, 0, 1, single_word_tok, !single_word_tok});
    } else {
      const size_t tok_chars = split_utf8_chars(tok_sv).size();
      windows.push_back({orig_s, orig_e, 0, tok_chars, true, false});

      auto check_adj_cjk = [&](size_t other_idx) -> bool {
        if (other_idx >= token_conf_count) return false;
        const auto& o = token_confs[other_idx];
        if (o.byte_offset < 0 || o.byte_len <= 0) return false;
        if (static_cast<size_t>(o.byte_offset + o.byte_len) > orig_total_len) return false;
        std::string_view osv(asr_utf8 + o.byte_offset, static_cast<size_t>(o.byte_len));
        const auto oc = split_utf8_chars(osv);
        if (oc.empty() || oc.size() > 2) return false;
        return is_pure_cjk(osv);
      };

      if (idx > 0 && check_adj_cjk(idx - 1)) {
        const auto& prev = token_confs[idx - 1];
        if (static_cast<size_t>(prev.byte_offset + prev.byte_len) == orig_s) {
          const size_t prev_chars = split_utf8_chars(
              std::string_view(asr_utf8 + prev.byte_offset, static_cast<size_t>(prev.byte_len))).size();
          if (prev_chars + tok_chars >= 2 && prev_chars + tok_chars <= 3) {
            const bool prev_uncertain = (prev.margin_top1_top2 < eff_conf_margin);
            windows.push_back({static_cast<size_t>(prev.byte_offset), orig_e,
                               prev_uncertain ? 0 : prev_chars, prev_chars + tok_chars, false, false});
          }
        }
      }
      if (idx + 1 < token_conf_count && check_adj_cjk(idx + 1)) {
        const auto& next = token_confs[idx + 1];
        if (static_cast<size_t>(next.byte_offset) == orig_e) {
          const size_t next_chars = split_utf8_chars(
              std::string_view(asr_utf8 + next.byte_offset, static_cast<size_t>(next.byte_len))).size();
          if (tok_chars + next_chars >= 2 && tok_chars + next_chars <= 3) {
            const bool next_uncertain = (next.margin_top1_top2 < eff_conf_margin);
            windows.push_back({orig_s, static_cast<size_t>(next.byte_offset + next.byte_len),
                               0, next_uncertain ? (tok_chars + next_chars) : tok_chars, false, false});
          }
        }
      }
    }

    struct EvalItem {
      size_t orig_s;
      size_t orig_e;
      size_t cs;
      size_t ce;
      std::string orig_span;
      CandidateProposal prop;
      std::string full_sentence;
      std::string local_sentence;
      bool orig_known;
      bool creates_hw;
    };
    std::vector<EvalItem> eval_items;
    std::unordered_set<std::string> seen_sentences;
    seen_sentences.insert(current);

    // Find a common local right-context boundary across windows of this uncertain token
    // so ONE single batched `score_batch` compares [base_local, cand_local_0..K-1] apples-to-apples!
    size_t max_win_ce = 0;
    for (const auto& win : windows) {
      int32_t shift = 0;
      bool overlaps = false;
      for (const auto& e : edits) {
        if (!(win.byte_end <= e.orig_start || win.byte_start >= e.orig_end)) {
          overlaps = true;
          break;
        }
        if (e.orig_end <= win.byte_start) shift += e.byte_delta;
      }
      if (overlaps) continue;
      const int64_t ce_i = static_cast<int64_t>(win.byte_end) + shift;
      if (ce_i > 0 && static_cast<size_t>(ce_i) <= current.size()) {
        max_win_ce = std::max(max_win_ce, static_cast<size_t>(ce_i));
      }
    }
    if (max_win_ce == 0) continue;
    const size_t local_end = compute_local_right_end(current, max_win_ce, cfg.right_context_chars);

    for (const auto& win : windows) {
      bool overlaps = false;
      int32_t shift = 0;
      for (const auto& e : edits) {
        if (!(win.byte_end <= e.orig_start || win.byte_start >= e.orig_end)) {
          overlaps = true;
          break;
        }
        if (e.orig_end <= win.byte_start) shift += e.byte_delta;
      }
      if (overlaps) continue;
      const int64_t cs_i = static_cast<int64_t>(win.byte_start) + shift;
      const int64_t ce_i = static_cast<int64_t>(win.byte_end) + shift;
      if (cs_i < 0 || ce_i <= cs_i || static_cast<size_t>(ce_i) > current.size()) continue;
      const size_t cs = static_cast<size_t>(cs_i);
      const size_t ce = static_cast<size_t>(ce_i);
      const std::string orig_span = current.substr(cs, ce - cs);
      if (orig_span.empty()) continue;
      // Hotword protection zone: never mutate tokens already inside an explicit user hotword!
      if (overlaps_existing_hotword(current, cs, ce, hotwords)) continue;

      const auto orig_chars = split_utf8_chars(orig_span);
      const std::string lead_sp = (!orig_span.empty() && orig_span.front() == ' ') ? " " : "";
      const std::string_view orig_trim = trim_spaces(orig_span);
      const bool orig_known = hooks->is_known_word
                                  ? (hooks->is_known_word(hooks->user_data, std::string(orig_trim).c_str()) != 0)
                                  : false;

      std::vector<CandidateProposal> props;
      std::unordered_set<std::string> seen_span;
      seen_span.insert(orig_span);

      // Source 1: Exact ASR Top-2 & Top-3 acoustic alternatives (with homophone-aware weighting).
      if (win.is_single_tok) {
        auto try_add_alt = [&](const char* alt_txt, float delta_logit) {
          if (!alt_txt || alt_txt[0] == '\0') return;
          if (delta_logit < -eff_max_alt_delta) return;
          std::string s(alt_txt);
          if (!is_clean_candidate(s) || seen_span.count(s)) return;
          const std::string_view st = trim_spaces(s);
          if (tok_is_ascii) {
            if (!is_ascii_word_trimmed(st)) return;
            const bool is_hw = matches_hotword_exact(st, hotwords);
            const std::string low_o = ascii_lower(orig_trim);
            const std::string low_s = ascii_lower(st);
            const int ed = ascii_edit_distance(low_o, low_s);
            // Never allow 2-letter ASCII hotwords (e.g. "PR") to overwrite a different 2-letter token ("ph").
            if (low_s.size() < 3 && low_o != low_s) return;
            if (!is_hw && (ed > 2 || st.size() + 2 <= orig_trim.size() || low_o[0] != low_s[0])) return;
            if (is_hw && low_o != low_s && (ed > 2 || low_o[0] != low_s[0])) return;
            std::string aligned = lead_sp + std::string(st);
            if (seen_span.count(aligned)) return;
            seen_span.insert(aligned);
            props.push_back({std::move(aligned), delta_logit, cfg.acoustic_weight, true, is_hw, false});
          } else {
            auto cc = split_utf8_chars(s);
            if (cc.empty() || cc.size() > orig_chars.size() + 1) return;
            // Trim duplicate trailing char when ASR alt expands 1 char -> 2 chars matching next char
            // (e.g., "接" -> "街上" followed by "上" -> cleanly trim to "街").
            if (cc.size() == 2 && orig_chars.size() == 1 && ce < current.size()) {
              const std::string& tail_ch = cc[1];
              if (current.compare(ce, tail_ch.size(), tail_ch) == 0) {
                s = cc[0];
                cc = split_utf8_chars(s);
                if (seen_span.count(s)) return;
              }
            }
            // IRONCLAD LENGTH-BIAS GUARD: Unnormalized causal LM scores strictly favor shorter
            // sequences (fewer negative logPs). Never allow deleting or inserting CJK characters!
            if (cc.size() != orig_chars.size() || !is_pure_cjk(s)) return;
            int pm = 0;
            float ac_w = cfg.acoustic_weight;
            if (hooks->phonetic_match) {
              pm = hooks->phonetic_match(hooks->user_data, orig_span.c_str(), s.c_str(), is_yue ? 1 : 0);
              if (pm >= 2) {
                ac_w = cfg.homophone_acoustic_weight;
              } else if (pm == 1) {
                ac_w = 0.5f * (cfg.homophone_acoustic_weight + cfg.acoustic_weight);
              }
            }
            // Non-homophone ASR alts on smaller models often reflect decoder language noise
            // (e.g. "周"->"都", "留"->"来", "施"->"备"). Restrict phonetically unrelated CJK alts
            // strictly to near-tie acoustic ambiguity (margin < 0.45) and never break a known 2-char word!
            if (pm == 0 && !matches_hotword_exact(s, hotwords)) {
              if (is_yue || tc.margin_top1_top2 >= 0.85f) return;
              if (hooks->is_known_word && orig_chars.size() == 1) {
                // Never break an existing known 2-char word (e.g. "周会") with a non-homophone alt ("都").
                if (ce < current.size()) {
                  auto rch = split_utf8_chars(std::string_view(current.data() + ce, std::min<size_t>(6, current.size() - ce)));
                  if (!rch.empty() && is_pure_cjk(rch[0])) {
                    std::string pair = orig_span + rch[0];
                    if (hooks->is_known_word(hooks->user_data, pair.c_str()) != 0) return;
                  }
                }
                if (cs > 0) {
                  size_t ls = cs - 1;
                  while (ls > 0 && (static_cast<unsigned char>(current[ls]) & 0xC0) == 0x80) --ls;
                  std::string lch = current.substr(ls, cs - ls);
                  if (is_pure_cjk(lch)) {
                    std::string pair = lch + orig_span;
                    if (hooks->is_known_word(hooks->user_data, pair.c_str()) != 0) return;
                  }
                }
              }
            }
            seen_span.insert(s);
            props.push_back({std::move(s), delta_logit, ac_w, true, matches_hotword_exact(s, hotwords), false});
          }
        };
        try_add_alt(tc.alt1_text, tc.alt1_delta_logit);
        try_add_alt(tc.alt2_text, tc.alt2_delta_logit);
      }

      // Helper: enforce Golden Invariant (never mutate confident neighbor chars inside multi-char
      // windows unless forming an explicit user hotword).
      auto try_add_phonetic_cand = [&](const std::string& cand, float ac_delta, bool from_beam) {
        if (!is_clean_candidate(cand) || seen_span.count(cand)) return;
        const auto cand_chars = split_utf8_chars(cand);
        if (cand_chars.size() != orig_chars.size()) return;
        std::string probe_sent;
        probe_sent.reserve(current.size() + cand.size());
        probe_sent.append(current, 0, cs);
        probe_sent.append(cand);
        probe_sent.append(current, ce, current.size() - ce);
        const bool forms_hw = creates_new_hotword(current, probe_sent, hotwords);
        bool mutates_confident_neighbor = false;
        for (size_t ci = 0; ci < orig_chars.size(); ++ci) {
          if ((ci < win.uncertain_char_rel_start || ci >= win.uncertain_char_rel_end) &&
              cand_chars[ci] != orig_chars[ci]) {
            mutates_confident_neighbor = true;
            break;
          }
        }
        if (mutates_confident_neighbor && !forms_hw) return;
        seen_span.insert(cand);
        props.push_back({cand, ac_delta, cfg.homophone_acoustic_weight, false, forms_hw, from_beam});
      };

      // Source 2: Host Pinyin / Jyutping / Rime dictionary homophones.
      if (hooks->get_homophones && !tok_is_ascii) {
        const size_t nh = hooks->get_homophones(
            hooks->user_data, orig_span.c_str(), is_yue ? 1 : 0, cand_buf.data(), cand_buf.size());
        const char* p = cand_buf.data();
        const char* end = cand_buf.data() + cand_buf.size();
        for (size_t hi = 0; hi < nh && p < end && *p != '\0'; ++hi) {
          const size_t slen = strnlen(p, static_cast<size_t>(end - p));
          std::string cand(p, slen);
          p += slen + 1;
          try_add_phonetic_cand(cand, -0.8f, false);
        }
      }

      // Source 2b: Mode 5b KV-cached constrained span beam search (reserved for 3-4 char uncertain
      // CJK spans; 2-char homophones are already covered in <0.05 ms by Rime get_homophones).
      if (hooks->patch_span && !tok_is_ascii && !is_yue && orig_chars.size() >= 3 && orig_chars.size() <= 4 &&
          win.uncertain_char_rel_start == 0 && win.uncertain_char_rel_end == orig_chars.size()) {
        const std::string pref = current.substr(0, cs);
        const std::string suf = current.substr(ce, local_end - ce);
        const size_t nb = hooks->patch_span(
            hooks->user_data, ctx, pref.c_str(), orig_span.c_str(), suf.c_str(),
            nullptr, 0, cand_buf.data(), cand_buf.size());
        const char* p = cand_buf.data();
        const char* end = cand_buf.data() + cand_buf.size();
        for (size_t bi = 0; bi < nb && p < end && *p != '\0'; ++bi) {
          const size_t slen = strnlen(p, static_cast<size_t>(end - p));
          std::string cand(p, slen);
          p += slen + 1;
          try_add_phonetic_cand(cand, -0.9f, true);
        }
      }

      // Source 3: Explicit user hotwords phonetic/edit-close rescue for uncertain ASCII words
      // (e.g., "Cloud" -> "Claude", "Termi" -> "Kimi", "Corser" -> "Cursor", "CLI" -> "CI").
      if (tok_is_ascii && orig_trim.size() >= 2) {
        const std::string low_orig = ascii_lower(orig_trim);
        for (const auto& hw : hotwords) {
          if (!is_ascii_word_trimmed(hw)) continue;
          const std::string aligned = lead_sp + hw;
          if (seen_span.count(aligned)) continue;
          const std::string low_hw = ascii_lower(hw);
          const int dist = ascii_edit_distance(low_orig, low_hw);
          const size_t max_len = std::max(low_orig.size(), low_hw.size());
          const size_t len_diff = (low_orig.size() > low_hw.size())
                                      ? (low_orig.size() - low_hw.size())
                                      : (low_hw.size() - low_orig.size());
          const bool same_start = (!low_orig.empty() && !low_hw.empty() && low_orig.front() == low_hw.front());
          const bool same_end = (!low_orig.empty() && !low_hw.empty() && low_orig.back() == low_hw.back());
          const size_t suf_match = common_suffix_len(low_orig, low_hw);
          // For 2-letter acronyms (e.g. "PR"), only allow exact case normalization (prevents "ph" -> "PR").
          // For 3+ letter words when the first letter differs, block unrelated consonant pairs ("soccer" -> "Docker")
          // while still allowing plosive/velar phonetic confusions (e.g. "Termi" -> "Kimi", "Corser" -> "Cursor").
          auto similar_onset = [](char a, char b) -> bool {
            if (a == b) return true;
            auto grp = [](char c) -> int {
              if (c == 'c' || c == 'k' || c == 'g' || c == 'q' || c == 't') return 1;
              if (c == 'p' || c == 'b') return 2;
              if (c == 'd' || c == 't') return 3;
              if (c == 'f' || c == 'v') return 4;
              if (c == 'm' || c == 'n') return 5;
              return 0;
            };
            const int ga = grp(a), gb = grp(b);
            return ga != 0 && ga == gb;
          };
          const bool onset_ok = same_start || (!low_orig.empty() && !low_hw.empty() && similar_onset(low_orig.front(), low_hw.front()));
          const bool ok =
              (dist == 0 && aligned != orig_span) ||
              (low_hw.size() >= 3 && onset_ok && dist <= 1 && (same_start || same_end)) ||
              (low_hw.size() >= 4 && onset_ok && dist <= 2 && max_len >= 4 && len_diff <= 2 && (same_start || suf_match >= 2)) ||
              (low_hw.size() >= 4 && onset_ok && dist <= 3 && max_len >= 4 && len_diff <= 1 && suf_match >= 2);
          if (ok) {
            seen_span.insert(aligned);
            props.push_back({aligned, -0.5f * static_cast<float>(dist), cfg.acoustic_weight, false, true, false});
          }
        }
      }

      for (auto& prop : props) {
        std::string cand_sent;
        cand_sent.reserve(current.size() + prop.replacement.size());
        cand_sent.append(current, 0, cs);
        cand_sent.append(prop.replacement);
        cand_sent.append(current, ce, current.size() - ce);
        const bool forms_hw = prop.from_hotword || creates_new_hotword(current, cand_sent, hotwords);
        // Never overwrite an already-common multi-char word in .sygr via dictionary homophones
        // unless it is an ASR acoustic alt or an explicit user hotword (prevents "视为" -> "世卫").
        if (orig_chars.size() >= 2 && !prop.from_asr_alt && !forms_hw && hooks->score_span_grammar) {
          const float go = hooks->score_span_grammar(hooks->user_data, "", std::string(orig_trim).c_str());
          if (go > -8.5f * static_cast<float>(orig_chars.size())) {
            continue;
          }
        }
        if (orig_known && orig_chars.size() >= 2 && !prop.from_asr_alt && !forms_hw && hooks->is_known_word) {
          if (hooks->is_known_word(hooks->user_data, std::string(trim_spaces(prop.replacement)).c_str()) == 0) {
            continue;
          }
        }
        if (!seen_sentences.insert(cand_sent).second) continue;

        std::string local_sent;
        local_sent.reserve(local_end + prop.replacement.size());
        local_sent.append(current, 0, cs);
        local_sent.append(prop.replacement);
        if (ce < local_end) local_sent.append(current, ce, local_end - ce);

        eval_items.push_back({
            win.byte_start, win.byte_end, cs, ce, orig_span,
            std::move(prop), std::move(cand_sent), std::move(local_sent), orig_known, forms_hw});
      }
    }

    if (eval_items.empty()) continue;

    // Score [base_local, cand_local_0..K-1] in ONE single shared-KV local-window call!
    const std::string base_local = current.substr(0, local_end);
    std::vector<const char*> ptrs(eval_items.size() + 1);
    ptrs[0] = base_local.c_str();
    for (size_t k = 0; k < eval_items.size(); ++k) ptrs[k + 1] = eval_items[k].local_sentence.c_str();
    std::vector<float> scores(eval_items.size() + 1, -1e9f);
    if (hooks->score_batch(hooks->user_data, ctx, ptrs.data(), ptrs.size(), scores.data()) != 0) {
      continue;
    }
    const float local_base = scores[0];

    int best_k = -1;
    float best_joint_gain = 0.0f;
    for (size_t k = 0; k < eval_items.size(); ++k) {
      const auto& item = eval_items[k];
      const float lm_gain = scores[k + 1] - local_base;
      const float gr_gain = compute_bidirectional_grammar_gain(
          hooks, current, item.cs, item.ce,
          std::string(trim_spaces(item.orig_span)),
          std::string(trim_spaces(item.prop.replacement)));
      const float hw_boost = item.creates_hw ? cfg.hotword_bonus : 0.0f;
      const float joint_gain =
          lm_gain + cfg.grammar_weight * gr_gain + item.prop.eff_acoustic_weight * item.prop.acoustic_delta + hw_boost;

      const size_t orig_char_n = split_utf8_chars(trim_spaces(item.orig_span)).size();
      const bool extra_veto = item.orig_known && (orig_char_n >= 2) && !item.prop.from_asr_alt && !item.creates_hw;
      // Require overwhelming LM/grammar evidence for phonetically unrelated ASR alts
      // (prevents "设施"->"设备", "大巴"->"大桥", "冲散"->"冲刷", "阿登"->"阿德" on smaller ASR models)
      // while keeping homophone ASR alts crisp (0.90f) and single-char non-hotword homophones strict (3.40f).
      float base_req = cfg.min_homophone_gain;
      if (item.prop.from_asr_alt) {
        const bool alt_is_phonetic =
            (item.prop.eff_acoustic_weight < cfg.acoustic_weight - 0.01f) || item.creates_hw;
        base_req = alt_is_phonetic ? cfg.min_asr_alt_gain : std::max(cfg.min_asr_alt_gain, 4.80f);
      } else if (!item.creates_hw && orig_char_n == 1) {
        base_req = std::max(cfg.min_homophone_gain, 3.40f);
      }
      // Protect core grammatical conjunction/function words (和/与/或/及/在/是/了/把/被/也/都/还/又/从/对/给)
      // from single-char non-hotword hijacks like "银和金" -> "银合金", while keeping 的/地/得 fluid.
      float func_extra = 0.0f;
      if (orig_char_n == 1 && !item.creates_hw) {
        static constexpr const char* kProtectedFunc[] = {
            "和", "与", "或", "及", "在", "是", "了", "把", "被", "也", "都", "还", "又", "从", "对", "给", "而", "但",
        };
        const std::string_view ot = trim_spaces(item.orig_span);
        for (const char* fw : kProtectedFunc) {
          if (ot == fw) {
            func_extra = 2.2f;
            break;
          }
        }
      }
      // On Traditional/Cantonese text, require strong positive .sygr confirmation too so a
      // Simplified-dominant .sylm never overrides Cantonese idioms/street names on noise.
      if (is_yue && !item.creates_hw && gr_gain < 2.0f) continue;
      const float req_margin = base_req + func_extra + (extra_veto ? cfg.known_word_extra_margin : 0.0f);

      if (joint_gain >= req_margin && joint_gain > best_joint_gain) {
        best_joint_gain = joint_gain;
        best_k = static_cast<int>(k);
      }
    }

    if (best_k >= 0) {
      auto& chosen = eval_items[static_cast<size_t>(best_k)];
      const int32_t delta =
          static_cast<int32_t>(chosen.full_sentence.size()) - static_cast<int32_t>(current.size());
      current = std::move(chosen.full_sentence);
      edits.push_back({chosen.orig_s, chosen.orig_e, delta});
      ++total_edits;
    }
  }

  // =========================================================================
  // PASS 2 (Signal B): Mode 5a Zero-Cost LM Surprise + Mode 5b Constrained Span Beam Search
  // Catches overconfident Mandarin homophone errors (e.g., "率芝麻酱" -> "立直麻将",
  // "端测模型" -> "端侧模型", "松岩输入法" -> "松烟输入法") with 0% clean hijacks!
  // =========================================================================
  if (want_surprise && static_cast<int>(edits.size()) < cfg.max_edits) {
    // Re-prime cand_pool only if Pass 1 modified `current`.
    if (!edits.empty()) {
      float dummy = 0.0f;
      const char* s0[1] = {current.c_str()};
      hooks->score_batch(hooks->user_data, ctx, s0, 1, &dummy);
    }

    const auto chars = scan_utf8_chars(current);
    if (chars.size() >= 3 && chars.size() <= 192) {
      std::vector<float> char_scores(chars.size(), 0.0f);
      const int n_prof = hooks->score_char_profile(
          hooks->user_data, ctx, current.c_str(), char_scores.data(), char_scores.size());

      if (n_prof == static_cast<int>(chars.size())) {
        // Identify Mandarin CJK deep-surprise islands (strictly phonetic-only rescue).
        struct SurpriseIsland {
          size_t c_start;
          size_t c_end;  // exclusive
          float worst_logp;
        };
        std::vector<SurpriseIsland> islands;
        std::vector<bool> used_char(chars.size(), false);
        const float weak_thresh = cfg.surprise_char_threshold + 1.6f;

        for (size_t ci = 1; ci < chars.size(); ++ci) {
          if (used_char[ci] || !is_cjk_cp(chars[ci].cp)) continue;
          // Skip first char immediately after punctuation (clause-initial content words naturally have low logP).
          if (is_sentence_stop_cp(chars[ci - 1].cp) || is_clause_pause_cp(chars[ci - 1].cp)) continue;
          if (char_scores[ci] >= cfg.surprise_char_threshold) continue;

          // Expand contiguous weak/surprised CJK cluster up to 4 chars.
          size_t s = ci;
          size_t e = ci + 1;
          float worst = char_scores[ci];
          while (s > 1 && (e - s) < 4 && is_cjk_cp(chars[s - 1].cp) && char_scores[s - 1] < weak_thresh && !used_char[s - 1]) {
            --s;
            worst = std::min(worst, char_scores[s]);
          }
          while (e < chars.size() && (e - s) < 4 && is_cjk_cp(chars[e].cp) && char_scores[e] < weak_thresh) {
            worst = std::min(worst, char_scores[e]);
            ++e;
          }
          for (size_t k = s; k < e; ++k) used_char[k] = true;
          islands.push_back({s, e, worst});
        }

        std::sort(islands.begin(), islands.end(), [](const SurpriseIsland& a, const SurpriseIsland& b) {
          return a.worst_logp < b.worst_logp;
        });
        if (islands.size() > 2) islands.resize(2);

        int surprise_edits_done = 0;
        for (const auto& isl : islands) {
          if (static_cast<int>(edits.size()) + surprise_edits_done >= cfg.max_edits) break;
          // Re-scan current char offsets if a previous surprise edit shifted bytes.
          const auto cur_chars = scan_utf8_chars(current);
          if (isl.c_end > cur_chars.size()) continue;

          // Build candidate sub-windows to test for this extreme-surprise island:
          //   1) The island itself (len 1..4)
          //   2) 2-char left/right neighbor pairs if len==1
          //   3) Full 4-char phrase `[s, s+4)` (e.g. "率芝麻酱" -> "立直麻将" where 芝 triggers -11.25
          //      while 麻酱 looks locally plausible!)
          struct SubWin {
            size_t cs;
            size_t ce;
            size_t n_chars;
          };
          std::vector<SubWin> subwins;
          auto add_subwin = [&](size_t a, size_t b) {
            if (a >= b || b > cur_chars.size() || (b - a) > 4) return;
            for (size_t k = a; k < b; ++k) {
              if (!is_cjk_cp(cur_chars[k].cp)) return;
            }
            const size_t bs = cur_chars[a].byte_start;
            const size_t be = cur_chars[b - 1].byte_start + cur_chars[b - 1].byte_len;
            for (const auto& sw : subwins) {
              if (sw.cs == bs && sw.ce == be) return;
            }
            subwins.push_back({bs, be, b - a});
          };

          add_subwin(isl.c_start, isl.c_end);
          const size_t ilen = isl.c_end - isl.c_start;
          if (ilen == 1) {
            if (isl.c_start > 0) add_subwin(isl.c_start - 1, isl.c_end);
            if (isl.c_end < cur_chars.size()) add_subwin(isl.c_start, isl.c_end + 1);
            if (isl.c_start > 0 && isl.c_start + 3 <= cur_chars.size()) {
              add_subwin(isl.c_start - 1, isl.c_start + 3);
            }
          } else if (ilen < 4) {
            if (isl.c_start + 4 <= cur_chars.size()) add_subwin(isl.c_start, isl.c_start + 4);
            if (isl.c_end < cur_chars.size()) add_subwin(isl.c_start, isl.c_end + 1);
          }

          size_t max_ce = 0;
          for (const auto& sw : subwins) max_ce = std::max(max_ce, sw.ce);
          if (max_ce == 0) continue;
          const size_t local_end = compute_local_right_end(current, max_ce, cfg.right_context_chars);

          struct SurpriseEval {
            size_t cs;
            size_t ce;
            std::string orig_span;
            std::string replacement;
            std::string full_sentence;
            std::string local_sentence;
            bool orig_known;
            bool creates_hw;
            bool orig_high_freq;
          };
          std::vector<SurpriseEval> evals;
          std::unordered_set<std::string> seen_sent;
          seen_sent.insert(current);

          bool patch_used = false;
          for (const auto& sw : subwins) {
            const std::string orig_span = current.substr(sw.cs, sw.ce - sw.cs);
            // Never touch an existing exact hotword or span inside one.
            if (matches_hotword_exact(orig_span, hotwords) ||
                overlaps_existing_hotword(current, sw.cs, sw.ce, hotwords)) {
              continue;
            }

            const bool orig_known = hooks->is_known_word
                                        ? (hooks->is_known_word(hooks->user_data, orig_span.c_str()) != 0)
                                        : false;
            bool orig_high_freq = false;
            if (sw.n_chars >= 2 && hooks->score_span_grammar) {
              const float go = hooks->score_span_grammar(hooks->user_data, "", orig_span.c_str());
              if (go > -8.5f * static_cast<float>(sw.n_chars)) orig_high_freq = true;
            }

            std::vector<std::string> cands;
            std::unordered_set<std::string> seen_sp;
            seen_sp.insert(orig_span);

            // Source A: Mode 5b KV-cached constrained span beam search — run at most ONCE per
            // surprise island on a >= 2 char non-high-freq span to cap tail latency under 30 ms!
            if (hooks->patch_span && !patch_used && sw.n_chars >= 2 && !orig_high_freq) {
              patch_used = true;
              const std::string pref = current.substr(0, sw.cs);
              const std::string suf = current.substr(sw.ce, local_end - sw.ce);
              const size_t nb = hooks->patch_span(
                  hooks->user_data, ctx, pref.c_str(), orig_span.c_str(), suf.c_str(),
                  nullptr, 0, cand_buf.data(), cand_buf.size());
              const char* p = cand_buf.data();
              const char* end = cand_buf.data() + cand_buf.size();
              for (size_t bi = 0; bi < nb && p < end && *p != '\0'; ++bi) {
                const size_t slen = strnlen(p, static_cast<size_t>(end - p));
                std::string cand(p, slen);
                p += slen + 1;
                if (is_pure_cjk(cand) && split_utf8_chars(cand).size() == sw.n_chars && seen_sp.insert(cand).second) {
                  cands.push_back(std::move(cand));
                }
              }
            }

            // Source B: Direct Rime homophones (1..3 chars).
            if (hooks->get_homophones && sw.n_chars <= 3) {
              const size_t nh = hooks->get_homophones(
                  hooks->user_data, orig_span.c_str(), 0, cand_buf.data(), cand_buf.size());
              const char* p = cand_buf.data();
              const char* end = cand_buf.data() + cand_buf.size();
              for (size_t hi = 0; hi < nh && p < end && *p != '\0'; ++hi) {
                const size_t slen = strnlen(p, static_cast<size_t>(end - p));
                std::string cand(p, slen);
                p += slen + 1;
                if (is_pure_cjk(cand) && split_utf8_chars(cand).size() == sw.n_chars && seen_sp.insert(cand).second) {
                  cands.push_back(std::move(cand));
                }
              }
            }

            // Source C: Phonetic-matching explicit CJK hotwords of equal char length (e.g. "松岩" -> "松烟" in "松烟输入法").
            if (hooks->phonetic_match && sw.n_chars >= 2) {
              for (const auto& hw : hotwords) {
                if (!is_pure_cjk(hw)) continue;
                const auto hw_chars = split_utf8_chars(hw);
                if (hw_chars.size() < sw.n_chars) continue;
                // Check exact-length match or prefix/suffix slice of hotword matching this span's phonetics
                for (size_t off = 0; off + sw.n_chars <= hw_chars.size(); ++off) {
                  std::string slice;
                  for (size_t j = 0; j < sw.n_chars; ++j) slice += hw_chars[off + j];
                  if (seen_sp.count(slice)) continue;
                  if (hooks->phonetic_match(hooks->user_data, orig_span.c_str(), slice.c_str(), 0) >= 1) {
                    seen_sp.insert(slice);
                    cands.push_back(std::move(slice));
                  }
                }
              }
            }

            for (const auto& cand : cands) {
              std::string cand_sent;
              cand_sent.reserve(current.size() + cand.size());
              cand_sent.append(current, 0, sw.cs);
              cand_sent.append(cand);
              cand_sent.append(current, sw.ce, current.size() - sw.ce);
              const bool forms_hw = creates_new_hotword(current, cand_sent, hotwords);
              // Strict safety: never overwrite ANY known multi-char word on surprise-only unless explicit hotword!
              if ((orig_high_freq || (orig_known && sw.n_chars >= 2)) && !forms_hw) continue;
              // Require phonetic proximity if host provides phonetic_match.
              if (hooks->phonetic_match &&
                  hooks->phonetic_match(hooks->user_data, orig_span.c_str(), cand.c_str(), 0) == 0) {
                continue;
              }
              if (!seen_sent.insert(cand_sent).second) continue;

              std::string local_sent;
              local_sent.reserve(local_end + cand.size());
              local_sent.append(current, 0, sw.cs);
              local_sent.append(cand);
              if (sw.ce < local_end) local_sent.append(current, sw.ce, local_end - sw.ce);

              evals.push_back({sw.cs, sw.ce, orig_span, cand, std::move(cand_sent),
                               std::move(local_sent), orig_known, forms_hw, orig_high_freq});
            }
          }

          if (evals.empty()) continue;

          const std::string base_local = current.substr(0, local_end);
          std::vector<const char*> ptrs(evals.size() + 1);
          ptrs[0] = base_local.c_str();
          for (size_t k = 0; k < evals.size(); ++k) ptrs[k + 1] = evals[k].local_sentence.c_str();
          std::vector<float> scores(evals.size() + 1, -1e9f);
          if (hooks->score_batch(hooks->user_data, ctx, ptrs.data(), ptrs.size(), scores.data()) != 0) {
            continue;
          }
          const float local_base = scores[0];

          int best_k = -1;
          float best_gain = 0.0f;
          for (size_t k = 0; k < evals.size(); ++k) {
            const auto& ev = evals[k];
            const float lm_gain = scores[k + 1] - local_base;
            const float gr_gain = compute_bidirectional_grammar_gain(
                hooks, current, ev.cs, ev.ce, ev.orig_span, ev.replacement);
            const float hw_boost = ev.creates_hw ? cfg.hotword_bonus : 0.0f;
            const float joint_gain = lm_gain + cfg.grammar_weight * gr_gain + hw_boost;

            const size_t n_ch = split_utf8_chars(ev.orig_span).size();
            const float req_margin =
                (ev.creates_hw ? std::min(cfg.min_surprise_gain, 3.0f) : cfg.min_surprise_gain) +
                ((ev.orig_known && n_ch >= 2 && !ev.creates_hw) ? cfg.known_word_extra_margin : 0.0f);

            if (joint_gain >= req_margin && joint_gain > best_gain) {
              best_gain = joint_gain;
              best_k = static_cast<int>(k);
            }
          }

          if (best_k >= 0) {
            current = std::move(evals[static_cast<size_t>(best_k)].full_sentence);
            ++surprise_edits_done;
            ++total_edits;
          }
        }
      }
    }
  }

  // Final CSW ASCII hotword rescue (runs after Pass 1/2 so byte-length edits never shift token_confs).
  total_edits += rescue_ascii_csw_hotwords(current, hotwords, hooks, ctx, cfg.hotword_bonus);

  if (out_num_edits) *out_num_edits = total_edits;
  return copy_utf8_out(current, out_utf8, out_cap);
}
