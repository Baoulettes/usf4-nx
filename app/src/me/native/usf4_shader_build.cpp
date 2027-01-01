#include "usf4_shader_build.h"

#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#ifdef _WIN32
#include <thread>
#else
#include <pthread.h>
#endif

#include "sa2_shader_library.h"
#include "usf4_shader_compile.h"
#include <xxhash.h>

namespace fs = std::filesystem;

namespace usf4::shaders {
namespace {

using Bytes = std::vector<uint8_t>;
using Found = std::set<Bytes>;  // conteneurs uniques, dans un ordre stable
using Log = std::function<void(const std::string&)>;

constexpr size_t kChunk = 4u << 20;
constexpr size_t kOverlap = 1u << 20;  // taille maximale acceptée d'un conteneur

uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint32_t Le32(const uint8_t* p) { return uint32_t(p[3]) << 24 | uint32_t(p[2]) << 16 | uint32_t(p[1]) << 8 | p[0]; }

// Taille du conteneur qui commence en p, 0 si ce n'en est pas un (mêmes bornes que extract_game_shaders.py).
size_t ContainerSize(const uint8_t* p, size_t available) {
  if (available < 28 || p[0] != 0x10 || p[1] != 0x2A || p[2] != 0x11 || p[3] > 1) return 0;
  const uint64_t header = Be32(p + 4), code = Be32(p + 8);
  if (header < 12 || header > (1u << 20) || !code || code > (1u << 20) || code % 4) return 0;
  const uint64_t total = header + code;
  return total >= 28 && total <= available && total <= kOverlap ? size_t(total) : 0;
}

void ScanContainers(const uint8_t* data, size_t size, size_t limit, Found& found) {
  for (size_t i = 0; i < limit && i + 28 <= size; i += 4)
    if (const size_t n = ContainerSize(data + i, size - i)) found.emplace(data + i, data + i + n);
}

// Flux "#EMZ" : en-tête de 16 octets, puis deflate brut.
void ScanEmz(std::ifstream& f, uint64_t at, Found& found) {
  uint8_t head[16];
  f.clear();
  f.seekg(std::streamoff(at));
  if (!f.read(reinterpret_cast<char*>(head), 16)) return;
  const uint32_t size = Le32(head + 8), offset = Le32(head + 12);
  if (!size || size >= (64u << 20) || offset < 16 || offset >= 4096) return;
  Bytes in(size_t(size) + (1u << 16)), out(size);
  f.seekg(std::streamoff(at + offset));
  f.read(reinterpret_cast<char*>(in.data()), std::streamsize(in.size()));
  z_stream z{};
  if (inflateInit2(&z, -15) != Z_OK) return;
  z.next_in = in.data();
  z.avail_in = uInt(f.gcount());
  z.next_out = out.data();
  z.avail_out = uInt(out.size());
  inflate(&z, Z_FINISH);
  const bool complete = z.total_out == size;
  inflateEnd(&z);
  if (complete) ScanContainers(out.data(), out.size(), out.size(), found);
}

// Lecture par morceaux : un .nxpack fait plusieurs Go.
void ScanFile(const fs::path& path, Found& found, const Log& log) {
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  if (!f) return;
  const uint64_t size = uint64_t(f.tellg());
  Bytes buffer(kChunk + kOverlap);
  for (uint64_t base = 0; base < size; base += kChunk) {
    if (size > (512u << 20) && base && base % (256u << 20) == 0)
      log("  lecture " + std::to_string(base >> 20) + " / " + std::to_string(size >> 20) + " Mo, " +
          std::to_string(found.size()) + " shaders");
    f.clear();
    f.seekg(std::streamoff(base));
    f.read(reinterpret_cast<char*>(buffer.data()), std::streamsize(buffer.size()));
    const size_t n = size_t(f.gcount());
    const size_t limit = std::min(n, kChunk);
    ScanContainers(buffer.data(), n, limit, found);
    for (size_t i = 0; i < limit && i + 4 <= n; ++i)
      if (std::memcmp(buffer.data() + i, "#EMZ", 4) == 0) ScanEmz(f, base + i, found);
  }
}

void ScanGameData(const fs::path& root, Found& found, const Log& log) {
  std::error_code ec;
  log(" ouverture " + root.string());
  if (fs::is_regular_file(root, ec)) return ScanFile(root, found, log);
  for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
    if (!it->is_regular_file(ec)) continue;
    std::string ext = it->path().extension().string();
    for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (ext == ".wmv" || ext == ".xex") continue;
    log(" lecture " + it->path().filename().string());
    ScanFile(it->path(), found, log);
  }
}

void ScanDumps(const fs::path& root, Found& found) {
  std::error_code ec;
  for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
    const std::string name = it->path().filename().string();
    if (!it->is_regular_file(ec) || it->path().extension() != ".bin" ||
        (name.rfind("vs_", 0) != 0 && name.rfind("ps_", 0) != 0))
      continue;
    std::ifstream f(it->path(), std::ios::binary);
    Bytes data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (ContainerSize(data.data(), data.size()) == data.size() && !data.empty()) found.insert(std::move(data));
  }
}

struct Job {
  const std::vector<const Bytes*>* todo;
  std::atomic<size_t> next{0};
  std::mutex mutex;
  std::vector<sa2::native::Shader> done;
  size_t failed = 0;
  const Log* log;
};

void* Worker(void* argument) {
  Job& job = *static_cast<Job*>(argument);
  for (size_t i; (i = job.next++) < job.todo->size();) {
    const Bytes& container = *(*job.todo)[i];
    sa2::native::Shader s;
    std::string error;
    char id[32];
    std::snprintf(id, sizeof(id), "%016llx",
                  static_cast<unsigned long long>(XXH3_64bits(container.data(), container.size())));
    {
      std::lock_guard<std::mutex> lock(job.mutex);
      (*job.log)(" compile " + std::string(id));
    }
    const bool ok = Compile(container, s.spirv, error);
    std::lock_guard<std::mutex> lock(job.mutex);
    if (ok) {
      s.original = container;
      s.fingerprint = XXH3_64bits(container.data(), container.size());
      s.vertices = (container[3] & 1) != 0;
      job.done.push_back(std::move(s));
    } else {
      ++job.failed;
      (*job.log)(std::string("shader ") + id + " refusé : " + error.substr(0, 400));
    }
    if ((i + 1) % 10 == 0) (*job.log)(std::to_string(i + 1) + " / " + std::to_string(job.todo->size()));
  }
  return nullptr;
}

// Le traducteur et glslang sont récursifs : les piles par défaut de la console sont trop petites.
void RunWorkers(Job& job) {
#ifdef _WIN32
  std::thread a(Worker, &job), b(Worker, &job);
  Worker(&job);
  a.join();
  b.join();
#else
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 2u << 20);
  std::vector<pthread_t> threads;
  for (int i = 0; i < 3; ++i) {
    pthread_t t;
    if (pthread_create(&t, &attr, Worker, &job) == 0) threads.push_back(t);
  }
  pthread_attr_destroy(&attr);
  if (threads.empty()) Worker(&job);
  for (pthread_t t : threads) pthread_join(t, nullptr);
#endif
}

void Write(const fs::path& path, const Bytes& data) {
  std::ofstream f(path, std::ios::binary | std::ios::trunc);
  f.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
  f.close();
  if (!f) throw std::runtime_error("écriture impossible : " + path.string());
}

std::filesystem::path With(std::filesystem::path path, const char* suffix) {
  path += suffix;
  return path;
}

// Remplace le paquet et son index ; l'ancien paquet reste en .bak.
void Replace(const fs::path& package_path, std::vector<sa2::native::Shader> all) {
  const Bytes package = sa2::native::PackShaders(std::move(all));
  const Bytes index = sa2::native::IndexShaders(package);
  const fs::path temporary = With(package_path, ".tmp"), index_path = With(package_path, ".idx"),
                 backup = With(package_path, ".bak");
  std::error_code ec;
  Write(temporary, package);
  fs::remove(index_path, ec);
  if (fs::exists(package_path, ec)) {
    fs::remove(backup, ec);
    fs::rename(package_path, backup);
  }
  fs::rename(temporary, package_path);
  Write(index_path, index);
}

}  // namespace

// Enregistrement : taille du conteneur, nombre de mots SPIR-V, somme de contrôle, puis les deux.
void AppendPending(const fs::path& package, const std::vector<uint8_t>& container,
                   const std::vector<uint32_t>& spirv) {
  Bytes body(container);
  const uint8_t* words = reinterpret_cast<const uint8_t*>(spirv.data());
  body.insert(body.end(), words, words + spirv.size() * 4);
  const uint32_t sizes[2] = {uint32_t(container.size()), uint32_t(spirv.size())};
  const uint64_t check = XXH3_64bits(body.data(), body.size());
  if (std::FILE* f = std::fopen(With(package, ".new").string().c_str(), "ab")) {
    std::fwrite(sizes, 1, sizeof(sizes), f);
    std::fwrite(&check, 1, sizeof(check), f);
    std::fwrite(body.data(), 1, body.size(), f);
    std::fclose(f);
  }
}

bool SavePackage(const fs::path& package, std::vector<sa2::native::Shader> shaders, std::string& error) try {
  Replace(package, std::move(shaders));
  std::error_code ec;
  fs::remove(With(package, ".new"), ec);
  return true;
} catch (const std::exception& e) {
  error = e.what();
  return false;
}

void MergePending(const fs::path& package, const Log& log) try {
  {  // coupure pendant un remplacement : reprendre la copie de secours
    std::error_code restore;
    if (!fs::exists(package, restore) && fs::exists(With(package, ".bak"), restore))
      fs::rename(With(package, ".bak"), package);
  }
  const fs::path pending = With(package, ".new");
  std::error_code ec;
  if (!fs::exists(pending, ec)) return;
  sa2::native::LibraryShaders old;
  if (fs::exists(package, ec)) old.Load(package);
  std::vector<sa2::native::Shader> all(old.shaders().begin(), old.shaders().end());
  std::set<Bytes> known;
  size_t added = 0;
  {
    std::ifstream f(pending, std::ios::binary);
    uint32_t sizes[2];
    uint64_t check;
    while (f.read(reinterpret_cast<char*>(sizes), sizeof(sizes)) && f.read(reinterpret_cast<char*>(&check), 8)) {
      if (sizes[0] < 28 || sizes[0] > kOverlap || !sizes[1] || sizes[1] > (1u << 22)) break;
      Bytes body(sizes[0] + size_t(sizes[1]) * 4);
      // Un dernier enregistrement coupé (console éteinte) est ignoré.
      if (!f.read(reinterpret_cast<char*>(body.data()), std::streamsize(body.size())) ||
          XXH3_64bits(body.data(), body.size()) != check)
        break;
      sa2::native::Shader s;
      s.original.assign(body.begin(), body.begin() + sizes[0]);
      if (old.Search(s.original) || !known.insert(s.original).second) continue;
      s.spirv.resize(sizes[1]);
      std::memcpy(s.spirv.data(), body.data() + sizes[0], size_t(sizes[1]) * 4);
      s.fingerprint = XXH3_64bits(s.original.data(), s.original.size());
      s.vertices = (s.original[3] & 1) != 0;
      all.push_back(std::move(s));
      ++added;
    }
  }
  if (added) Replace(package, std::move(all));
  fs::remove(pending, ec);
  log(std::to_string(added) + " shaders ajoutés à " + package.string());
} catch (const std::exception& e) {
  log(std::string("fusion impossible : ") + e.what());
}

void UpdatePackage(const BuildPaths& paths, const Log& log) try {
  std::error_code ec;
  sa2::native::LibraryShaders old;
  const bool exists = fs::exists(paths.package, ec);
  if (exists) old.Load(paths.package);  // paquet illisible : on n'y touche pas (catch)

  Found found;
  for (const auto& d : paths.dumps) ScanDumps(d, found);
  if (!exists) {
    log("pas de paquet : recherche des shaders dans les fichiers du jeu");
    for (const auto& g : paths.game_data) ScanGameData(g, found, log);
    log(std::to_string(found.size()) + " shaders trouvés");
  }
  std::vector<const Bytes*> todo;
  for (const auto& c : found)
    if (!exists || !old.Search(c)) todo.push_back(&c);
  if (todo.empty()) {
    if (!exists) log("AUCUN shader trouvé : le jeu va les enregistrer dans shaders/, relancez-le ensuite");
    return;
  }

  log("compilation de " + std::to_string(todo.size()) + " shaders");
  Job job;
  job.todo = &todo;
  job.log = &log;
  CompilerInit();
  RunWorkers(job);
  CompilerShutdown();
  log(std::to_string(job.done.size()) + " compilés, " + std::to_string(job.failed) + " refusés");
  if (job.done.empty()) return;

  std::vector<sa2::native::Shader> all(old.shaders().begin(), old.shaders().end());
  all.insert(all.end(), std::make_move_iterator(job.done.begin()), std::make_move_iterator(job.done.end()));
  Replace(paths.package, std::move(all));
  log("paquet écrit : " + paths.package.string());
} catch (const std::exception& e) {
  log(std::string("abandon : ") + e.what());
}

}  // namespace usf4::shaders
