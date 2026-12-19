//
// Copyright 2002 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Symbol table for parsing. The design principles and most of the functionality are documented in
// the header file.
//

#if defined(_MSC_VER)
#    pragma warning(disable : 4718)
#endif

#include "compiler/translator/SymbolTable.h"
#include "common/unsafe_buffers.h"

#include <algorithm>
#include <cstdlib>

#include "angle_gl.h"
#include "compiler/translator/ImmutableString.h"
#include "compiler/translator/IntermNode.h"
#include "compiler/translator/StaticType.h"
#include "compiler/translator/util.h"

namespace sh
{
namespace
{
bool CheckShaderType(Shader expected, GLenum actual)
{
    switch (expected)
    {
        case Shader::ALL:
            return true;
        case Shader::FRAGMENT:
            return actual == GL_FRAGMENT_SHADER;
        case Shader::VERTEX:
            return actual == GL_VERTEX_SHADER;
        case Shader::COMPUTE:
            return actual == GL_COMPUTE_SHADER;
        case Shader::GEOMETRY:
            return actual == GL_GEOMETRY_SHADER;
        case Shader::GEOMETRY_EXT:
            return actual == GL_GEOMETRY_SHADER_EXT;
        case Shader::TESS_CONTROL_EXT:
            return actual == GL_TESS_CONTROL_SHADER_EXT;
        case Shader::TESS_EVALUATION_EXT:
            return actual == GL_TESS_EVALUATION_SHADER_EXT;
        case Shader::NOT_COMPUTE:
            return actual != GL_COMPUTE_SHADER;
        default:
            UNREACHABLE();
            return false;
    }
}

}  // namespace

class TSymbolTable::TSymbolTableLevel
{
  public:
    TSymbolTableLevel() = default;

    bool insert(TSymbol *symbol);

#ifdef ANGLE_IR
    void redeclare(TSymbol *symbol);
#endif

    // Insert a function using its unmangled name as the key.
    void insertUnmangled(TFunction *function);

    TSymbol *find(const ImmutableString &name) const;

  private:
    using tLevel        = TUnorderedMap<ImmutableString,
                                        TSymbol *,
                                        ImmutableString::FowlerNollVoHash<sizeof(size_t)>>;
    using tLevelPair    = const tLevel::value_type;
    using tInsertResult = std::pair<tLevel::iterator, bool>;

    tLevel level;
};

bool TSymbolTable::TSymbolTableLevel::insert(TSymbol *symbol)
{
    // returning true means symbol was added to the table
    tInsertResult result = level.insert(tLevelPair(symbol->getMangledName(), symbol));
    return result.second;
}

#ifdef ANGLE_IR
void TSymbolTable::TSymbolTableLevel::redeclare(TSymbol *symbol)
{
    // returning true means symbol was added to the table
    level.insert_or_assign(symbol->getMangledName(), symbol);
}
#endif

void TSymbolTable::TSymbolTableLevel::insertUnmangled(TFunction *function)
{
    level.insert(tLevelPair(function->name(), function));
}

TSymbol *TSymbolTable::TSymbolTableLevel::find(const ImmutableString &name) const
{
    tLevel::const_iterator it = level.find(name);
    if (it == level.end())
        return nullptr;
    else
        return (*it).second;
}

TSymbolTable::TSymbolTable()
    : mGlobalInvariant(false),
      mUniqueIdCounter(0),
      mShaderType(GL_FRAGMENT_SHADER),
      mShaderSpec(SH_GLES2_SPEC),
      mGlInVariableWithArraySize(nullptr)
{}

TSymbolTable::~TSymbolTable() = default;

bool TSymbolTable::isEmpty() const
{
    return mTable.empty();
}

bool TSymbolTable::atGlobalLevel() const
{
    return mTable.size() == 1u;
}

void TSymbolTable::push()
{
    mTable.emplace_back(new TSymbolTableLevel);
    mPrecisionStack.emplace_back(new PrecisionStackLevel);
}

void TSymbolTable::pop()
{
    mTable.pop_back();
    mPrecisionStack.pop_back();
}

const TFunction *TSymbolTable::markFunctionHasPrototypeDeclaration(
    const ImmutableString &mangledName,
    bool *hadPrototypeDeclarationOut) const
{
    TFunction *function         = findUserDefinedFunction(mangledName);
    *hadPrototypeDeclarationOut = function->hasPrototypeDeclaration();
    function->setHasPrototypeDeclaration();
    return function;
}

const TFunction *TSymbolTable::setFunctionParameterNamesFromDefinition(const TFunction *function,
                                                                       bool *wasDefinedOut) const
{
    TFunction *firstDeclaration = findUserDefinedFunction(function->getMangledName());
    ASSERT(firstDeclaration);
    // Note: 'firstDeclaration' could be 'function' if this is the first time we've seen function as
    // it would have just been put in the symbol table. Otherwise, we're looking up an earlier
    // occurance.
    if (function != firstDeclaration)
    {
        // The previous declaration should have the same parameters as the function definition
        // (parameter names may differ).
        firstDeclaration->shareParameters(*function);
    }

    *wasDefinedOut = firstDeclaration->isDefined();
    firstDeclaration->setDefined();
    return firstDeclaration;
}

bool TSymbolTable::setGlInArraySize(unsigned int inputArraySize, int shaderVersion)
{
    if (mGlInVariableWithArraySize)
    {
        return mGlInVariableWithArraySize->getType().getOutermostArraySize() == inputArraySize;
    }
    // Note: gl_in may be redeclared by the shader.
    const TSymbol *glPerVertexVar = find(ImmutableString("gl_in"), shaderVersion);
    ASSERT(glPerVertexVar);

    TType *glInType = new TType(static_cast<const TVariable *>(glPerVertexVar)->getType());
    glInType->sizeOutermostUnsizedArray(inputArraySize);
    mGlInVariableWithArraySize =
        new TVariable(this, glPerVertexVar->name(), glInType, glPerVertexVar->symbolType(),
                      TExtension::EXT_geometry_shader);
    return true;
}

void TSymbolTable::onGlInVariableRedeclaration(const TVariable *redeclaredGlIn)
{
    // There are 4 possibilities:
    //
    // 1. input primitive layout is set, then gl_in is encountered (not declared)
    // 2. input primitive layout is set, then gl_in is redeclared
    // 3. gl_in is redeclared with a size, then input primitive layout is set
    // 4. gl_in is redeclared without a size, then input primitive layout is set
    //
    // In case 1, setGlInArraySize declares mGlInVariableWithArraySize, but this function is not
    // called.
    //
    // In case 2, setGlInArraySize declares mGlInVariableWithArraySize, but we need to replace it
    // with the shader-declared gl_in (redeclaredGlIn).  The array size of
    // mGlInVariableWithArraySize and redeclaredGlIn should match (validated before the call).
    //
    // In case 3, this function is called when mGlInVariableWithArraySize is nullptr.  We set that
    // to redeclaredGlIn.  Later when the input primitive is encountered, setGlInArraySize verifies
    // that the size matches the expectation.
    //
    // In case 4, similarly this function is called when mGlInVariableWithArraySize is nullptr.
    // That is again set to redeclaredGlIn.  The parser needs to ensure this unsized array is sized
    // before calling setGlInArraySize which verifies the array sizes match.
    //
    // In all cases, basically mGlInVariableWithArraySize should be set to the redeclared variable.

    // If mGlInVariableWithArraySize is set when gl_in is redeclared, it's because gl_in was
    // sized before the redeclaration.  In that case, make sure the redeclared variable is also
    // sized.
    ASSERT(mGlInVariableWithArraySize == nullptr ||
           mGlInVariableWithArraySize->getType().getOutermostArraySize() ==
               redeclaredGlIn->getType().getOutermostArraySize());
    mGlInVariableWithArraySize = redeclaredGlIn;
}

const TVariable *TSymbolTable::getGlInVariableWithArraySize() const
{
    return mGlInVariableWithArraySize;
}

const TVariable *TSymbolTable::gl_FragData() const
{
    return static_cast<const TVariable *>(mBuiltInVars[static_cast<size_t>(VarIndex::gl_FragData)]);
}

const TVariable *TSymbolTable::gl_SecondaryFragDataEXT() const
{
    return static_cast<const TVariable *>(
        mBuiltInVars[static_cast<size_t>(VarIndex::gl_SecondaryFragDataEXT)]);
}

bool TSymbolTable::isSecondaryFragDataUsed() const
{
    // Extension variables may not always be initialized (saves some time at symbol table init).
    return gl_SecondaryFragDataEXT() != nullptr && isStaticallyUsed(*gl_SecondaryFragDataEXT());
}

TSymbolTable::VariableMetadata *TSymbolTable::getOrCreateVariableMetadata(const TVariable &variable)
{
    int id    = variable.uniqueId().get();
    auto iter = mVariableMetadata.find(id);
    if (iter == mVariableMetadata.end())
    {
        iter = mVariableMetadata.insert(std::make_pair(id, VariableMetadata())).first;
    }
    return &iter->second;
}

void TSymbolTable::markStaticUse(const TVariable &variable)
{
    auto metadata       = getOrCreateVariableMetadata(variable);
    metadata->staticUse = true;
}

bool TSymbolTable::isStaticallyUsed(const TVariable &variable) const
{
    ASSERT(!variable.getConstPointer());
    int id    = variable.uniqueId().get();
    auto iter = mVariableMetadata.find(id);
    return iter != mVariableMetadata.end() && iter->second.staticUse;
}

void TSymbolTable::addInvariantVarying(const TVariable &variable)
{
    ASSERT(atGlobalLevel());
    auto metadata       = getOrCreateVariableMetadata(variable);
    metadata->invariant = true;
}

bool TSymbolTable::isVaryingInvariant(const TVariable &variable) const
{
    ASSERT(atGlobalLevel());
    if (mGlobalInvariant && (IsShaderOutput(variable.getType().getQualifier())))
    {
        return true;
    }
    int id    = variable.uniqueId().get();
    auto iter = mVariableMetadata.find(id);
    return iter != mVariableMetadata.end() && iter->second.invariant;
}

void TSymbolTable::setGlobalInvariant(bool invariant)
{
    ASSERT(atGlobalLevel());
    mGlobalInvariant = invariant;
}

const TSymbol *TSymbolTable::find(const ImmutableString &name, int shaderVersion) const
{
    const TSymbol *userSymbol = findUserDefined(name);
    if (userSymbol)
    {
        return userSymbol;
    }

    return findBuiltIn(name, shaderVersion);
}

const TSymbol *TSymbolTable::findUserDefined(const ImmutableString &name) const
{
    int userDefinedLevel = static_cast<int>(mTable.size()) - 1;
    while (userDefinedLevel >= 0)
    {
        const TSymbol *symbol = mTable[userDefinedLevel]->find(name);
        if (symbol)
        {
            return symbol;
        }
        userDefinedLevel--;
    }

    return nullptr;
}

TFunction *TSymbolTable::findUserDefinedFunction(const ImmutableString &name) const
{
    // User-defined functions are always declared at the global level.
    ASSERT(!mTable.empty());
    return static_cast<TFunction *>(mTable[0]->find(name));
}

const TSymbol *TSymbolTable::findGlobal(const ImmutableString &name) const
{
    ASSERT(!mTable.empty());
    return mTable[0]->find(name);
}

const TSymbol *TSymbolTable::findGlobalWithConversion(
    const std::vector<ImmutableString> &names) const
{
    for (const ImmutableString &name : names)
    {
        const TSymbol *target = findGlobal(name);
        if (target != nullptr)
            return target;
    }
    return nullptr;
}

const TSymbol *TSymbolTable::findBuiltInWithConversion(const std::vector<ImmutableString> &names,
                                                       int shaderVersion) const
{
    for (const ImmutableString &name : names)
    {
        const TSymbol *target = findBuiltIn(name, shaderVersion);
        if (target != nullptr)
            return target;
    }
    return nullptr;
}

bool TSymbolTable::declare(TSymbol *symbol)
{
    ASSERT(!mTable.empty());
    // The following built-ins may be redeclared by the shader: gl_ClipDistance, gl_CullDistance,
    // gl_PerVertex, gl_in (EXT_geometry_shader), gl_Position, gl_PointSize
    // (EXT_separate_shader_objects), gl_LastFragData, gl_LastFragColorARM, gl_LastFragDepthARM and
    // gl_LastFragStencilARM.
    ASSERT(symbol->symbolType() == SymbolType::UserDefined ||
           (symbol->symbolType() == SymbolType::BuiltIn && IsRedeclarableBuiltIn(symbol->name())));
    ASSERT(!symbol->isFunction());
    return mTable.back()->insert(symbol);
}

#ifdef ANGLE_IR
void TSymbolTable::redeclare(TSymbol *symbol)
{
    ASSERT(!mTable.empty());
    ASSERT(symbol->symbolType() == SymbolType::UserDefined ||
           (symbol->symbolType() == SymbolType::BuiltIn && IsRedeclarableBuiltIn(symbol->name())));
    ASSERT(!symbol->isFunction());
    mTable.back()->redeclare(symbol);
}

bool TSymbolTable::declareInternal(TSymbol *symbol)
{
    ASSERT(!mTable.empty());
    ASSERT(symbol->symbolType() == SymbolType::AngleInternal);
    ASSERT(!symbol->isFunction());
    return mTable.back()->insert(symbol);
}
#endif

void TSymbolTable::declareUserDefinedFunction(TFunction *function, bool insertUnmangledName)
{
    ASSERT(!mTable.empty());
    if (insertUnmangledName)
    {
        // Insert the unmangled name to detect potential future redefinition as a variable.
        mTable[0]->insertUnmangled(function);
    }
    mTable[0]->insert(function);
}

void TSymbolTable::setDefaultPrecision(TBasicType type, TPrecision prec)
{
    int indexOfLastElement = static_cast<int>(mPrecisionStack.size()) - 1;
    // Uses map operator [], overwrites the current value
    (*mPrecisionStack[indexOfLastElement])[type] = prec;
}

TPrecision TSymbolTable::getDefaultPrecision(TBasicType type) const
{
    if (!SupportsPrecision(type))
        return EbpUndefined;

    // unsigned integers use the same precision as signed
    TBasicType baseType = (type == EbtUInt) ? EbtInt : type;

    int level = static_cast<int>(mPrecisionStack.size()) - 1;
    ASSERT(level >= 0);  // Just to be safe. Should not happen.
    // If we dont find anything we return this. Some types don't have predefined default precision.
    TPrecision prec = EbpUndefined;
    while (level >= 0)
    {
        PrecisionStackLevel::iterator it = mPrecisionStack[level]->find(baseType);
        if (it != mPrecisionStack[level]->end())
        {
            prec = (*it).second;
            break;
        }
        level--;
    }
    return prec;
}

void TSymbolTable::clearCompilationResults()
{
    mGlobalInvariant = false;
    mUniqueIdCounter = kFirstUserDefinedSymbolId;
    mVariableMetadata.clear();
    mGlInVariableWithArraySize = nullptr;

    // User-defined scopes should have already been cleared when the compilation finished.
    ASSERT(mTable.empty());
}

int TSymbolTable::nextUniqueIdValue()
{
    ASSERT(mUniqueIdCounter < std::numeric_limits<int>::max());
    return ++mUniqueIdCounter;
}

void TSymbolTable::initializeBuiltIns(sh::GLenum type,
                                      ShShaderSpec spec,
                                      const ShBuiltInResources &resources)
{
    mShaderType = type;
    mShaderSpec = spec;
    mResources  = resources;

    // We need just one precision stack level for predefined precisions.
    mPrecisionStack.emplace_back(new PrecisionStackLevel);

    switch (type)
    {
        case GL_FRAGMENT_SHADER:
        case GL_VERTEX_SHADER:
        case GL_COMPUTE_SHADER:
        case GL_GEOMETRY_SHADER_EXT:
        case GL_TESS_CONTROL_SHADER_EXT:
        case GL_TESS_EVALUATION_SHADER_EXT:
            // Lenient/precise default: highp avoids precision loss in shaders that rely on the
            // default precision and avoids requiring explicit float precision declarations.
            setDefaultPrecision(EbtInt, EbpHigh);
            setDefaultPrecision(EbtFloat, EbpHigh);
            break;
        default:
            UNREACHABLE();
    }

    // Set defaults for sampler types that have default precision, even those that are
    // only available if an extension exists.
    // New sampler types in ESSL3 don't have default precision. ESSL1 types do.
    initSamplerDefaultPrecision(EbtSampler2D);
    initSamplerDefaultPrecision(EbtSamplerCube);
    // SamplerExternalOES is specified in the extension to have default precision.
    initSamplerDefaultPrecision(EbtSamplerExternalOES);
    // SamplerExternal2DY2YEXT is specified in the extension to have default precision.
    initSamplerDefaultPrecision(EbtSamplerExternal2DY2YEXT);
    // It isn't specified whether Sampler2DRect has default precision.
    initSamplerDefaultPrecision(EbtSampler2DRect);

    if (spec < SH_GLES3_SPEC)
    {
        // Only set the default precision of shadow samplers in ESLL1. They become core in ESSL3
        // where they do not have a defalut precision.
        initSamplerDefaultPrecision(EbtSampler2DShadow);
    }

    setDefaultPrecision(EbtAtomicCounter, EbpHigh);

    initializeBuiltInVariables(type, spec, resources);
    mUniqueIdCounter = kFirstUserDefinedSymbolId;
}

void TSymbolTable::initSamplerDefaultPrecision(TBasicType samplerType)
{
    ASSERT(samplerType >= EbtGuardSamplerBegin && samplerType <= EbtGuardSamplerEnd);
    setDefaultPrecision(samplerType, EbpLow);
}

TSymbolTable::VariableMetadata::VariableMetadata() : staticUse(false), invariant(false) {}

const TSymbol *SymbolRule::get(ShShaderSpec shaderSpec,
                               int shaderVersion,
                               sh::GLenum shaderType,
                               const ShBuiltInResources &resources,
                               const TSymbolTableBase &symbolTable,
                               angle::Span<const TFunction> functions,
                               angle::Span<const TVariable> variables) const
{
    // Internal backend built-ins stay hidden from application shaders.
    if (mVersion == kESSLInternalBackendBuiltIns && shaderVersion != kESSLInternalBackendBuiltIns)
        return nullptr;

    if (!CheckShaderType(static_cast<Shader>(mShaders), shaderType))
        return nullptr;

    // Compatibility profile: all built-ins are visible in every shader language version.  Version
    // and extension metadata are used by FindMangledBuiltIn for preference/diagnostics only, not
    // for hiding the symbol.
    switch (static_cast<TargetKind>(mTargetKind))
    {
        case TargetKind::Function:
            return &functions[mIndex];
        case TargetKind::Variable:
            return &variables[mIndex];
        case TargetKind::MemberVariable:
            ASSERT(mIndex < static_cast<uint16_t>(TSymbolTableBase::VarIndex::EnumCount));
            return symbolTable.mBuiltInVars[mIndex];
        default:
            UNREACHABLE();
            return nullptr;
    }
}

namespace
{
int GetPrecisionRank(TPrecision precision)
{
    switch (precision)
    {
        case EbpLow:
            return 0;
        case EbpMedium:
            return 1;
        case EbpHigh:
            return 2;
        default:
            return 1;
    }
}
}  // namespace

const TSymbol *FindMangledBuiltIn(ShShaderSpec shaderSpec,
                                  int shaderVersion,
                                  sh::GLenum shaderType,
                                  const ShBuiltInResources &resources,
                                  const TSymbolTableBase &symbolTable,
                                  angle::Span<const SymbolRule> rules,
                                  angle::Span<const TFunction> functions,
                                  angle::Span<const TVariable> variables,
                                  TPrecision defaultFloatPrecision)
{
    // Prefer highp whenever the shader uses highp or has no explicit mediump preference and the
    // device supports it.  Shaders that explicitly default to mediump keep the mediump variants.
    const bool highpSupported =
        shaderType != GL_FRAGMENT_SHADER || resources.FragmentPrecisionHigh != 0;
    TPrecision preferredPrecision = defaultFloatPrecision;
    if (preferredPrecision == EbpMedium)
    {
        preferredPrecision = EbpMedium;
    }
    else
    {
        preferredPrecision = highpSupported ? EbpHigh : EbpMedium;
    }

    const TSymbol *bestSymbol = nullptr;
    int bestScore             = -1;

    for (const SymbolRule &rule : rules)
    {
        const TSymbol *symbol = rule.get(shaderSpec, shaderVersion, shaderType, resources,
                                         symbolTable, functions, variables);
        if (symbol == nullptr)
        {
            continue;
        }

        int score = 0;

        // Prefer the exact version, then the closest lower version, then a newer fallback.
        // The three ranges are disjoint so that a newer compatibility fallback can never beat a
        // symbol that was already available in the requested version (for example, ES1 should
        // prefer its own gl_ClipDistance over the ES3 one).
        const int ruleVersion = rule.version();
        if (ruleVersion == shaderVersion)
        {
            score += 300;
        }
        else if (ruleVersion <= shaderVersion)
        {
            score += 200 - std::min(100, shaderVersion - ruleVersion);
        }
        else
        {
            score += 50 - std::min(30, ruleVersion - shaderVersion);
        }

        // Core rules take precedence over extension variants of the same symbol.
        if (rule.isCore())
        {
            score += 30;
        }

        if (rule.isVariable() && symbol->isVariable())
        {
            const TPrecision symbolPrecision =
                static_cast<const TVariable *>(symbol)->getType().getPrecision();
            if (symbolPrecision == preferredPrecision)
            {
                score += 1000;
            }
            else
            {
                score += 50 * (4 - std::abs(GetPrecisionRank(symbolPrecision) -
                                            GetPrecisionRank(preferredPrecision)));
            }
        }

        if (score > bestScore)
        {
            bestScore  = score;
            bestSymbol = symbol;
        }
    }

    return bestSymbol;
}

bool UnmangledEntry::matches(const ImmutableString &name,
                             ShShaderSpec shaderSpec,
                             int shaderVersion,
                             sh::GLenum shaderType,
                             const TExtensionBehavior &extensions) const
{
    if (name != mName)
        return false;

    // Compatibility profile: only the shader stage restricts visibility.  Version and extension
    // conditions are diagnosed in ParseContext instead of hiding the name.
    return CheckShaderType(static_cast<Shader>(mShaderType), shaderType);
}
}  // namespace sh
