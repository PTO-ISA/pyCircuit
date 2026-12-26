#include "Target/GFIRToCpp/Support/CppSupport.h"

#include "pycircuit/Dialect/ACIR/ACIRDialect.h"

#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/raw_ostream.h"

#include <vector>

namespace acir::gfir_to_cpp {
namespace {

llvm::StringSet<> words(llvm::StringRef text) {
  llvm::StringSet<> result;
  llvm::SmallVector<llvm::StringRef> spellings;
  text.split(spellings, ' ');
  for (llvm::StringRef spelling : spellings)
    result.insert(spelling);
  return result;
}

// Check known <cstdint> macros where the model uses unprefixed names.
const llvm::StringSet<> &everywhereMacros() {
  static const llvm::StringSet<> names = words(
      "INT8_MIN INT8_MAX INT16_MIN INT16_MAX INT32_MIN INT32_MAX INT64_MIN "
      "INT64_MAX "
      "INT_LEAST8_MIN INT_LEAST8_MAX INT_LEAST16_MIN INT_LEAST16_MAX "
      "INT_LEAST32_MIN INT_LEAST32_MAX INT_LEAST64_MIN INT_LEAST64_MAX "
      "INT_FAST8_MIN INT_FAST8_MAX INT_FAST16_MIN INT_FAST16_MAX "
      "INT_FAST32_MIN INT_FAST32_MAX INT_FAST64_MIN INT_FAST64_MAX "
      "UINT8_MAX UINT16_MAX UINT32_MAX UINT64_MAX "
      "UINT_LEAST8_MAX UINT_LEAST16_MAX UINT_LEAST32_MAX UINT_LEAST64_MAX "
      "UINT_FAST8_MAX UINT_FAST16_MAX UINT_FAST32_MAX UINT_FAST64_MAX "
      "INTPTR_MIN INTPTR_MAX UINTPTR_MAX INTMAX_MIN INTMAX_MAX UINTMAX_MAX "
      "PTRDIFF_MIN PTRDIFF_MAX SIG_ATOMIC_MIN SIG_ATOMIC_MAX SIZE_MAX "
      "WCHAR_MIN WCHAR_MAX WINT_MIN WINT_MAX "
      "INT8_C INT16_C INT32_C INT64_C UINT8_C UINT16_C UINT32_C UINT64_C "
      "INTMAX_C UINTMAX_C");
  return names;
}

// The macros the system implementation has beyond those: the ones the C
// standard defines for the C headers its includes bring in.
const llvm::StringSet<> &systemMacros() {
  static const llvm::StringSet<> names = words(
      // stdio.h, stddef.h
      "NULL offsetof "
      "BUFSIZ EOF FILENAME_MAX FOPEN_MAX TMP_MAX L_tmpnam SEEK_SET SEEK_CUR "
      "SEEK_END stdin stdout stderr "
      // errno.h, locale.h
      "errno EDOM EILSEQ ERANGE "
      "LC_ALL LC_COLLATE LC_CTYPE LC_MONETARY LC_NUMERIC LC_TIME "
      // stdlib.h, time.h, wchar.h
      "EXIT_FAILURE EXIT_SUCCESS RAND_MAX MB_CUR_MAX "
      "CLOCKS_PER_SEC TIME_UTC WEOF");
  return names;
}

// Functions, objects and types the C standard library and the POSIX base
// headers declare at global scope. Only the top-level namespace of a design
// shares their scope: the generated files and the system implementation
// include stdio.h, stdint.h and others. A package named like one of them
// takes the encoded spelling, which is harmless where a toolchain does not
// declare the name. The list is the standard's; a type or function of one
// particular system is not known here, and a package named like it fails in
// the compiler's own words, as redeclared.
const llvm::StringSet<> &cLibraryGlobals() {
  static const llvm::StringSet<> names = words(
      // stdlib.h
      "abort abs atexit atoll atof atoi atol bsearch calloc div exit free "
      "getenv labs ldiv llabs lldiv malloc mblen mbstowcs mbtowc qsort rand "
      "realloc srand strtod strtof strtol strtold strtoll strtoul strtoull "
      "system wcstombs wctomb "
      // string.h
      "memchr memcmp memcpy memmove memset strcat strchr strcmp strcoll strcpy "
      "strcspn strerror strlen strncat strncmp strncpy strpbrk strrchr strspn "
      "strstr strtok strxfrm strnlen "
      // wchar.h and wctype.h
      "btowc fgetwc fgetws fputwc fputws fwide fwprintf fwscanf getwc getwchar "
      "mblen mbrlen mbrtowc mbsinit mbsrtowcs mbstowcs mbtowc putwc putwchar "
      "swprintf swscanf ungetwc vfwprintf vfwscanf vswprintf vswscanf wprintf "
      "wscanf wcrtomb wcscat wcschr wcscmp wcscoll wcscpy wcscspn wcsftime "
      "wcslen wcsncat wcsncmp wcsncpy wcspbrk wcsrchr wcsrtombs wcsspn wcsstr "
      "wcstok wcstombs wcswidth wcwidth wctob wctomb wctype wmemcmp wmemcpy "
      "wmemmove wmemset iswalnum iswalpha iswblank iswcntrl iswdigit iswgraph "
      "iswlower iswprint iswpunct iswspace iswupper iswxdigit iswctype "
      "towctrans towlower towupper wctrans "
      // ctype.h
      "isalnum isalpha isblank iscntrl isdigit isgraph islower isprint ispunct "
      "isspace isupper isxdigit tolower toupper "
      // time.h
      "asctime clock ctime difftime gmtime localtime mktime strftime time "
      "timespec_get "
      // stdio.h
      "clearerr fclose fdopen feof ferror fflush fgetc fgetpos fgets fopen "
      "fprintf fputc fputs fread freopen fscanf fseek fsetpos ftell fwrite "
      "getc getchar gets printf putc putchar puts remove rename rewind "
      "setbuf setvbuf snprintf sprintf sscanf tmpfile tmpnam ungetc vfprintf "
      "vprintf vscanf vsnprintf vsprintf "
      // math.h
      "acos asin atan atan2 cbrt ceil cos cosh exp fabs floor fmod frexp "
      "ldexp log log10 log2 modf pow remainder round sin sinh sqrt tan tanh "
      "trunc "
      // inttypes.h, locale.h
      "imaxabs imaxdiv setlocale localeconv strtoimax strtoumax "
      // types
      "div_t ldiv_t lldiv_t FILE fpos_t clock_t time_t tm timespec jmp_buf "
      "sig_atomic_t mbstate_t wint_t lconv "
      // stddef.h, stdint.h
      "size_t ptrdiff_t max_align_t intptr_t uintptr_t intmax_t uintmax_t "
      "int8_t int16_t int32_t int64_t uint8_t uint16_t uint32_t uint64_t "
      "int_least8_t int_least16_t int_least32_t int_least64_t "
      "uint_least8_t uint_least16_t uint_least32_t uint_least64_t "
      "int_fast8_t int_fast16_t int_fast32_t int_fast64_t uint_fast8_t "
      "uint_fast16_t uint_fast32_t uint_fast64_t "
      // sys/types.h
      "off_t ssize_t pid_t uid_t gid_t id_t mode_t dev_t ino_t nlink_t "
      "fsblkcnt_t fsfilcnt_t socklen_t key_t useconds_t suseconds_t clockid_t "
      "timer_t u_char u_short u_int u_long quad_t u_quad_t");
  return names;
}

} // namespace

std::pair<std::optional<unsigned>, WidthFlaw> bitsWidthOf(mlir::Type type) {
  auto bits = mlir::dyn_cast<acir::ac::BitsType>(type);
  auto literal = bits ? bits.getLiteralWidth() : acir::ac::MathIntAttr();
  if (!bits)
    return {std::nullopt, WidthFlaw::NotBits};
  if (!literal)
    return {std::nullopt, WidthFlaw::NotLiteral};
  llvm::APSInt width(literal.getCanonicalValue());
  // Compared as a number: getLimitedValue reports a width that does not fit
  // as the limit, which is also outside the range.
  if (width.isNegative() || width.isZero() || width.getLimitedValue() > 64)
    return {std::nullopt, WidthFlaw::OutsideRange};
  return {static_cast<unsigned>(width.getZExtValue()), WidthFlaw::None};
}

std::optional<std::uint64_t> literalInteger(mlir::Attribute value) {
  auto number = acir::ac::directBitsConstantInteger(value);
  if (!number)
    return std::nullopt;
  llvm::APSInt parsed(number.getCanonicalValue());
  if (parsed.isNegative() || parsed.getActiveBits() > 64)
    return std::nullopt;
  return parsed.getZExtValue();
}

std::string cppString(llvm::StringRef text) {
  std::string result;
  llvm::raw_string_ostream out(result);
  out << '"';
  out.write_escaped(text, false);
  out << '"';
  return result;
}

std::string pathComponent(llvm::StringRef name) {
  std::string result;
  llvm::raw_string_ostream out(result);
  for (const char *p = name.data(), *end = p + name.size(); p != end; ++p) {
    const unsigned char byte = static_cast<unsigned char>(*p);
    const bool plain = (byte >= 'a' && byte <= 'z') ||
                       (byte >= 'A' && byte <= 'Z') ||
                       (byte >= '0' && byte <= '9') || byte == '_';
    if (plain)
      out << static_cast<char>(byte);
    else
      out << '%' << llvm::utohexstr(byte, false, 2);
  }
  return result;
}

std::vector<std::string> designIdentifiers(const CppModel &model) {
  llvm::StringSet<> names;
  for (const Module &module : model.modules) {
    for (const std::string &space : module.namespaces)
      names.insert(space);
    names.insert(module.className);
    // A source Rule called UINT8_MAX never appears as a bare C++ token.
    for (const Rule &rule : module.rules) {
      names.insert("rule_" + rule.name);
      names.insert("fire_" + rule.name);
    }
    // Only the identifier of an indexed member can be a macro name.
    for (const Instance &instance : module.instances)
      names.insert(llvm::StringRef(instance.member).split('[').first);
  }
  std::vector<std::string> result;
  for (const auto &entry : names)
    result.push_back(entry.first().str());
  llvm::sort(result);
  return result;
}

std::string Module::qualifiedName() const {
  std::string result = "::";
  for (const std::string &space : namespaces)
    result += space + "::";
  result += className;
  return result;
}

bool isGeneratedMember(llvm::StringRef name) {
  return name == "Work" || name == "Xfer" || name == "Reset" ||
         name == "Bind" || name == "Collect" || name == "Discard" ||
         name == "CanXfer" || name == "sink" || name == "site_base" ||
         name == "path" || name == "failure" || name == "prepared" ||
         name == "logged" || name == "reached";
}

bool isReservedNamespace(llvm::StringRef name) {
  // pyc_root holds the root adapter and the driver of every model; pycircuit
  // is the public entry.
  return name == "pyc_model" || name == "pyc_root" || name == "pycircuit" ||
         name == "gfsim" || name == "std";
}

bool isCLibraryGlobalName(llvm::StringRef name) {
  return cLibraryGlobals().contains(name);
}

MacroKind macroKind(llvm::StringRef name) {
  if (everywhereMacros().contains(name) || systemMacros().contains(name))
    return MacroKind::HeaderMacro;
  // The GFSIM Runtime and pyCircuit name their macros in these prefixes.
  if (name.starts_with("GFSIM_") || name.starts_with("PYCIRCUIT_"))
    return MacroKind::ReservedPrefix;
  return MacroKind::None;
}

} // namespace acir::gfir_to_cpp
