#include "usf4_shader_compile.h"

#include "StandAlone/ResourceLimits.h"
#include <glslang/Public/ShaderLang.h>
#include <SPIRV/GlslangToSpv.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <exception>
#include <string_view>

#include "XenosRecomp/shader_recompiler.h"
#include "usf4_shader_common.inc"  // kShaderCommon[], généré par CMake depuis shader_common.h

namespace usf4::shaders {
namespace {

bool IsWord(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

void ReplaceAll(std::string& s, std::string_view from, std::string_view to) {
  for (size_t i = 0; (i = s.find(from, i)) != std::string::npos; i += to.size()) s.replace(i, from.size(), to);
}

// Position de la parenthèse fermante de celle ouverte en `open` ; les virgules de premier niveau vont dans `commas`.
size_t Closing(const std::string& s, size_t open, std::vector<size_t>* commas = nullptr) {
  int depth = 0, brackets = 0;
  for (size_t i = open; i < s.size(); ++i) {
    const char c = s[i];
    if (c == '(') ++depth;
    else if (c == ')') { if (--depth == 0) return i; }
    else if (c == '[' || c == '{') ++brackets;
    else if (c == ']' || c == '}') --brackets;
    else if (c == ',' && depth == 1 && brackets == 0 && commas) commas->push_back(i);
  }
  return std::string::npos;
}

// (MASSEFFECT_UBO ? A : vk::RawBufferLoad...) -> (A)
void UboOnly(std::string& s) {
  constexpr std::string_view key = "(MASSEFFECT_UBO ?";
  for (size_t i; (i = s.find(key)) != std::string::npos;) {
    const size_t end = Closing(s, i);
    if (end == std::string::npos) break;
    std::string a = s.substr(i + key.size(), end - i - key.size());
    if (const size_t colon = a.find(" : vk::RawBufferLoad"); colon != std::string::npos) a.resize(colon);
    s.replace(i, end + 1 - i, "(" + a + ")");
  }
}

// select(c, a, b) -> ((c) ? (a) : (b)). Un `0.0` face à un vecteur est élargi par le type de l'autre branche.
void SelectToTernary(std::string& s) {
  constexpr std::string_view key = "select(";
  size_t from = 0;
  for (size_t i; (i = s.find(key, from)) != std::string::npos;) {
    from = i + 1;
    if (i && IsWord(s[i - 1])) continue;
    std::vector<size_t> commas;
    const size_t open = i + key.size() - 1;
    const size_t end = Closing(s, open, &commas);
    if (end == std::string::npos || commas.size() != 2) continue;
    const std::string c = s.substr(open + 1, commas[0] - open - 1);
    const std::string a = s.substr(commas[0] + 1, commas[1] - commas[0] - 1);
    std::string b = s.substr(commas[1] + 1, end - commas[1] - 1);
    if (b == " 0.0" && c.find("(INDEX)") != std::string::npos) b = "(float4)0.0";
    s.replace(i, end + 1 - i, "((" + c + ") ? (" + a + ") : (" + b + "))");
  }
}

// `dword` et `texture` sont réservés par glslang. Les méthodes (.texture) et les #include ne sont pas touchés.
void RenameReserved(std::string& s, std::string_view word, std::string_view to) {
  for (size_t i = 0; (i = s.find(word, i)) != std::string::npos; i += word.size()) {
    const size_t end = i + word.size();
    if ((i && (IsWord(s[i - 1]) || s[i - 1] == '.')) || (end < s.size() && IsWord(s[end]))) continue;
    s.replace(i, word.size(), to);
  }
}

uint32_t Be(const std::vector<uint8_t>& c, size_t at) {
  return uint32_t(c[at]) << 24 | uint32_t(c[at + 1]) << 16 | uint32_t(c[at + 2]) << 8 | c[at + 3];
}

struct Program {
  size_t start = 0;                        // position du microcode dans le conteneur
  std::vector<uint32_t> words, declared;   // microcode, adresses déclarées (triées)
};

bool Parse(const std::vector<uint8_t>& c, Program& p) {
  if (c.size() < 28 || !(c[3] & 1)) return false;
  const size_t virtual_size = Be(c, 4), header = Be(c, 24);
  if (virtual_size > c.size() || header + 36 > virtual_size) return false;
  const size_t offset = Be(c, header), bytes = Be(c, header + 4);
  if (!bytes || bytes % 4 || offset + bytes > c.size() - virtual_size) return false;
  p.start = virtual_size + offset;
  for (size_t i = 0; i < bytes / 4; ++i) p.words.push_back(Be(c, p.start + i * 4));
  const size_t previous = Be(c, header + 24), count = Be(c, header + 28), at = header + 36 + previous * 4;
  if (count > 64 || previous > 1024 || at + count * 4 > virtual_size) return false;
  for (size_t i = 0; i < count; ++i) p.declared.push_back(Be(c, at + i * 4) & 4095);
  std::sort(p.declared.begin(), p.declared.end());
  return true;
}

// Adresses des instructions de lecture de sommet (déroulé des blocs EXEC).
std::vector<uint32_t> FetchAddresses(const std::vector<uint32_t>& w) {
  std::vector<uint32_t> result;
  size_t end = w.size() / 3;
  for (size_t pair = 0; pair < end; ++pair) {
    const uint64_t cf[2] = {uint64_t(w[pair * 3]) | uint64_t(w[pair * 3 + 1] & 0xFFFF) << 32,
                            uint64_t(w[pair * 3 + 1] >> 16) | uint64_t(w[pair * 3 + 2]) << 16};
    for (const uint64_t c : cf) {
      const unsigned op = (c >> 44) & 15;
      if (!((op >= 1 && op <= 6) || op == 13 || op == 14)) continue;
      const size_t first = c & 4095, count = (c >> 12) & 7;
      const unsigned sequence = (c >> 16) & 4095;
      if (first) end = std::min(end, first);
      for (size_t i = 0; i < count; ++i)
        if (((sequence >> (i * 2)) & 1) && (first + i) * 3 + 2 < w.size()) result.push_back(uint32_t(first + i));
    }
  }
  std::sort(result.begin(), result.end());
  result.erase(std::unique(result.begin(), result.end()), result.end());
  return result;
}

}  // namespace

bool RepairVertexHeader(const std::vector<uint8_t>& container,
                        const std::vector<const std::vector<uint8_t>*>& models, std::vector<uint8_t>& repaired) {
  Program loaded;
  if (!Parse(container, loaded)) return false;
  const std::vector<uint32_t> fetches = FetchAddresses(loaded.words);
  if (fetches.empty()) return false;
  const std::vector<uint8_t>* best = nullptr;
  size_t best_different = SIZE_MAX, best_start = 0;
  for (const std::vector<uint8_t>* model : models) {
    Program p;
    if (!Parse(*model, p) || p.words.size() != loaded.words.size() || p.declared != fetches) continue;
    bool same = true;
    for (const uint32_t f : fetches)
      same = same && std::equal(loaded.words.begin() + f * 3, loaded.words.begin() + f * 3 + 3, p.words.begin() + f * 3);
    if (!same) continue;
    size_t different = 0;
    for (size_t i = 0; i < p.words.size(); ++i) different += p.words[i] != loaded.words[i];
    if (different < best_different) {
      best = model;
      best_different = different;
      best_start = p.start;
    }
  }
  if (!best) return false;
  repaired = *best;
  std::memcpy(repaired.data() + best_start, container.data() + loaded.start, loaded.words.size() * 4);
  return true;
}

std::vector<uint8_t> WrapRawShader(const std::vector<uint32_t>& microcode, bool vertex) {
  std::vector<uint32_t> words = {vertex ? 0x102A1101u : 0x102A1100u, 0, uint32_t(microcode.size() * 4),
                                 0, 0, 0,  // ni table de constantes ni table de définitions
                                 36, 0, 0,
                                 // en-tête du shader : position et taille du microcode
                                 0, uint32_t(microcode.size() * 4), 0x0091000Fu, 0, 0x00080000u,
                                 vertex ? 0u : (16u << 5), 0};
  if (vertex) {
    // Aucune déclaration de sommet. Le chargeur (Read) exige 40 octets d'en-tête pour un vertex shader : sans les
    // mots de remplissage, il rejetait tous ces conteneurs.
    words.insert(words.end(), {0, 0, 0, 0, 0, 0});
  } else {
    words.push_back(1);  // écrit oC0
    for (uint32_t r = 0; r < 16; ++r) words.push_back(r << 8);
  }
  words[1] = uint32_t(words.size() * 4);
  words.insert(words.end(), microcode.begin(), microcode.end());
  std::vector<uint8_t> out;
  out.reserve(words.size() * 4);
  for (const uint32_t w : words)
    out.insert(out.end(), {uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w)});
  return out;
}

std::string AdaptForGlslang(std::string s) {
  // Le fetch indexé lit par adresse 64 bits, que glslang ne sait pas exprimer : son corps est retiré ici, et
  // Compile() refuse les shaders qui l'appellent.
  const size_t a = s.find("uint banjoVfetchWord(");
  const size_t b = s.find("float4 banjoVfetchPacked(");
  if (a != std::string::npos && b != std::string::npos && b > a)
    s.replace(a, b - a, "uint banjoVfetchWord(uint K, int dw_off) { return 0; }\n\n");
  UboOnly(s);
  RenameReserved(s, "dword", "dw_off");
  RenameReserved(s, "texture", "texObj");
  ReplaceAll(s, "(swappedTexcoords & (1ull << semanticIndex))", "(swappedTexcoords & (1u << semanticIndex))");
  ReplaceAll(s, "return select(isnan(texCoord), 0.0, frac(texCoord * getTexture2DDimensions(texObj) + offset - 0.5));",
             "float2 f = frac(texCoord * getTexture2DDimensions(texObj) + offset - 0.5); "
             "if (isnan(texCoord.x)) f.x = 0.0; if (isnan(texCoord.y)) f.y = 0.0; return f;");
  SelectToTernary(s);
  // any()/all() sur un seul booléen : DXC l'accepte, glslang en fait un OpAny sur un scalaire (SPIR-V invalide).
  std::string helpers;
  for (const std::string f : {"any", "all"}) {
    const std::string call = f + "(", mine = "usf4_" + f + "(";
    bool used = false;
    for (size_t i = 0; (i = s.find(call, i)) != std::string::npos; ++i) {
      if (i && IsWord(s[i - 1])) continue;
      s.replace(i, call.size(), mine);
      used = true;
    }
    if (!used) continue;
    helpers += "bool usf4_" + f + "(bool v) { return v; }\n";
    for (const char n : {'2', '3', '4'})
      helpers += "bool usf4_" + f + "(bool" + n + " v) { return " + f + "(v); }\n";
  }
  return helpers + s;
}

void CompilerInit() { glslang::InitializeProcess(); }
void CompilerShutdown() { glslang::FinalizeProcess(); }

bool Compile(const std::vector<uint8_t>& container, std::vector<uint32_t>& spirv, std::string& error) try {
  if (container.size() < 28) { error = "conteneur trop court"; return false; }
  const bool vertex = (container[3] & 1) != 0;

  ShaderRecompiler recompiler;
  recompiler.recompile(container.data(),
                       std::string_view(reinterpret_cast<const char*>(kShaderCommon), sizeof(kShaderCommon)));
  if (recompiler.out.empty()) { error = "traduction vide"; return false; }

  const size_t body = recompiler.out.find("void main(");
  if (body != std::string::npos && recompiler.out.find("banjoVfetch(", body) != std::string::npos) {
    error = "fetch de sommets indexé non géré par le chemin glslang";
    return false;
  }
  const std::string hlsl = AdaptForGlslang(std::string(recompiler.out));

  const EShLanguage stage = vertex ? EShLangVertex : EShLangFragment;
  glslang::TShader shader(stage);
  const char* source = hlsl.c_str();
  shader.setStrings(&source, 1);
  shader.setPreamble("#define __spirv__ 1\n");
  shader.setEntryPoint("main");
  shader.setSourceEntryPoint("main");
  shader.setEnvInput(glslang::EShSourceHlsl, stage, glslang::EShClientVulkan, 100);
  shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_2);
  shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_5);
  if (vertex) shader.setInvertY(true);  // -fvk-invert-y
  const auto messages = static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules | EShMsgReadHlsl |
                                                 EShMsgHlslOffsets | EShMsgHlslLegalization |
                                                 EShMsgHlslEnable16BitTypes);
  if (!shader.parse(&glslang::DefaultTBuiltInResource, 100, false, messages)) { error = shader.getInfoLog(); return false; }
  glslang::TProgram program;
  program.addShader(&shader);
  if (!program.link(messages)) { error = program.getInfoLog(); return false; }

  glslang::SpvOptions options;
  options.disableOptimizer = false;  // sans la légalisation, certains modules sont invalides
  spirv.clear();
  glslang::GlslangToSpv(*program.getIntermediate(stage), spirv, &options);
  if (spirv.empty()) { error = "glslang n'a rien produit"; return false; }
  return true;
} catch (const std::exception& e) {
  error = e.what();
  return false;
}

}  // namespace usf4::shaders
