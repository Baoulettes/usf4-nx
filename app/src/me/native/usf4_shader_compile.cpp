#include "usf4_shader_compile.h"

#include "StandAlone/ResourceLimits.h"
#include <glslang/Public/ShaderLang.h>
#include <SPIRV/GlslangToSpv.h>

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

}  // namespace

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
  return s;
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
