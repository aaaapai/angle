//
// Copyright 2018 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//

// Context_gles_1_0.cpp: Implements the GLES1-specific parts of Context.

#include "common/unsafe_buffers.h"
#include "libANGLE/Context.h"
#include "libANGLE/Context.inl.h"
#include "libANGLE/context_private_call.inl.h"

#include "common/mathutil.h"
#include "common/utilities.h"

#include "libANGLE/GLES1Renderer.h"
#include "libANGLE/queryconversions.h"
#include "libANGLE/queryutils.h"

namespace gl
{

void Context::clientActiveTexture(GLenum texture)
{
    getMutableGLES1State()->setClientTextureUnit(texture - GL_TEXTURE0);
    mStateCache.onGLES1ClientStateChange(this);
}

void Context::colorPointer(GLint size, VertexAttribType type, GLsizei stride, const void *ptr)
{
    // Note that we normalize data for UnsignedByte types. This is to match the behavior
    // of current native GLES drivers.
    vertexAttribPointer(vertexArrayIndex(ClientVertexArrayType::Color), size, type,
                        type == VertexAttribType::UnsignedByte, stride, ptr);
}

void Context::disableClientState(ClientVertexArrayType clientState)
{
    getMutableGLES1State()->setClientStateEnabled(clientState, false);
    ContextPrivateDisableVertexAttribArray(getMutablePrivateState(), getMutablePrivateStateCache(),
                                           vertexArrayIndex(clientState));
    mStateCache.onGLES1ClientStateChange(this);
}

void Context::enableClientState(ClientVertexArrayType clientState)
{
    getMutableGLES1State()->setClientStateEnabled(clientState, true);
    ContextPrivateEnableVertexAttribArray(getMutablePrivateState(), getMutablePrivateStateCache(),
                                          vertexArrayIndex(clientState));
    mStateCache.onGLES1ClientStateChange(this);
}

void Context::getFixedv(GLenum pname, GLfixed *data)
{
    GLenum nativeType;
    unsigned int numParams;
    const bool paramFound = getQueryParameterInfo(pname, &nativeType, &numParams);
    if (ANGLE_UNLIKELY(!paramFound))
    {
        return;  // Avoid crashing with invalid apps running with no validation.
    }

    std::vector<GLfloat> dataf(numParams, 0);
    CastStateValues(this, nativeType, pname, numParams, dataf.data());

    for (unsigned int i = 0; i < numParams; i++)
    {
        ANGLE_UNSAFE_TODO(data[i]) = ConvertFloatToFixed(dataf[i]);
    }
}

void Context::getTexParameterxv(TextureType targetPacked, GLenum pname, GLfixed *params)
{
    const Texture *const texture = getTextureByType(targetPacked);
    QueryTexParameterxv(this, texture, pname, params);
}

void Context::normalPointer(VertexAttribType type, GLsizei stride, const void *ptr)
{
    vertexAttribPointer(vertexArrayIndex(ClientVertexArrayType::Normal), 3, type, GL_FALSE, stride,
                        ptr);
}

void Context::texCoordPointer(GLint size, VertexAttribType type, GLsizei stride, const void *ptr)
{
    vertexAttribPointer(vertexArrayIndex(ClientVertexArrayType::TextureCoord), size, type, GL_FALSE,
                        stride, ptr);
}

void Context::texParameterx(TextureType targetPacked, GLenum pname, GLfixed param)
{
    Texture *const texture = getTextureByType(targetPacked);
    SetTexParameterx(this, texture, pname, param);
}

void Context::texParameterxv(TextureType targetPacked, GLenum pname, const GLfixed *params)
{
    Texture *const texture = getTextureByType(targetPacked);
    SetTexParameterxv(this, texture, pname, params);
}

void Context::vertexPointer(GLint size, VertexAttribType type, GLsizei stride, const void *ptr)
{
    vertexAttribPointer(vertexArrayIndex(ClientVertexArrayType::Vertex), size, type, GL_FALSE,
                        stride, ptr);
}

// GL_OES_draw_texture
void Context::drawTexf(float x, float y, float z, float width, float height)
{
    getMutableGLES1State()->markUsed();
    ensureGLES1Renderer();
    mGLES1Renderer->drawTexture(this, &mState, getMutableGLES1State(), x, y, z, width, height);
}

void Context::drawTexfv(const GLfloat *coords)
{
    getMutableGLES1State()->markUsed();
    ensureGLES1Renderer();
    ANGLE_UNSAFE_TODO(mGLES1Renderer->drawTexture(this, &mState, getMutableGLES1State(), coords[0],
                                                  coords[1], coords[2], coords[3], coords[4]));
}

void Context::drawTexi(GLint x, GLint y, GLint z, GLint width, GLint height)
{
    getMutableGLES1State()->markUsed();
    ensureGLES1Renderer();
    mGLES1Renderer->drawTexture(this, &mState, getMutableGLES1State(), static_cast<GLfloat>(x),
                                static_cast<GLfloat>(y), static_cast<GLfloat>(z),
                                static_cast<GLfloat>(width), static_cast<GLfloat>(height));
}

void Context::drawTexiv(const GLint *coords)
{
    getMutableGLES1State()->markUsed();
    ensureGLES1Renderer();
    ANGLE_UNSAFE_TODO(mGLES1Renderer->drawTexture(
        this, &mState, getMutableGLES1State(), static_cast<GLfloat>(coords[0]),
        static_cast<GLfloat>(coords[1]), static_cast<GLfloat>(coords[2]),
        static_cast<GLfloat>(coords[3]), static_cast<GLfloat>(coords[4])));
}

void Context::drawTexs(GLshort x, GLshort y, GLshort z, GLshort width, GLshort height)
{
    getMutableGLES1State()->markUsed();
    ensureGLES1Renderer();
    mGLES1Renderer->drawTexture(this, &mState, getMutableGLES1State(), static_cast<GLfloat>(x),
                                static_cast<GLfloat>(y), static_cast<GLfloat>(z),
                                static_cast<GLfloat>(width), static_cast<GLfloat>(height));
}

void Context::drawTexsv(const GLshort *coords)
{
    getMutableGLES1State()->markUsed();
    ensureGLES1Renderer();
    ANGLE_UNSAFE_TODO(mGLES1Renderer->drawTexture(
        this, &mState, getMutableGLES1State(), static_cast<GLfloat>(coords[0]),
        static_cast<GLfloat>(coords[1]), static_cast<GLfloat>(coords[2]),
        static_cast<GLfloat>(coords[3]), static_cast<GLfloat>(coords[4])));
}

void Context::drawTexx(GLfixed x, GLfixed y, GLfixed z, GLfixed width, GLfixed height)
{
    getMutableGLES1State()->markUsed();
    ensureGLES1Renderer();
    mGLES1Renderer->drawTexture(this, &mState, getMutableGLES1State(), ConvertFixedToFloat(x),
                                ConvertFixedToFloat(y), ConvertFixedToFloat(z),
                                ConvertFixedToFloat(width), ConvertFixedToFloat(height));
}

void Context::drawTexxv(const GLfixed *coords)
{
    getMutableGLES1State()->markUsed();
    ensureGLES1Renderer();
    ANGLE_UNSAFE_TODO(mGLES1Renderer->drawTexture(
        this, &mState, getMutableGLES1State(), ConvertFixedToFloat(coords[0]),
        ConvertFixedToFloat(coords[1]), ConvertFixedToFloat(coords[2]),
        ConvertFixedToFloat(coords[3]), ConvertFixedToFloat(coords[4])));
}

// GL_OES_matrix_palette
void Context::currentPaletteMatrix(GLuint matrixpaletteindex)
{
    getMutableGLES1State()->setCurrentPaletteMatrix(matrixpaletteindex);
}

void Context::loadPaletteFromModelViewMatrix()
{
    getMutableGLES1State()->loadPaletteFromModelViewMatrix();
}

void Context::matrixIndexPointer(GLint size, GLenum type, GLsizei stride, const void *pointer)
{
    getMutableGLES1State()->setMatrixIndexSize(size);
    vertexAttribPointer(vertexArrayIndex(ClientVertexArrayType::MatrixIndex), size,
                        FromGLenum<VertexAttribType>(type), GL_FALSE, stride, pointer);
}

void Context::weightPointer(GLint size, GLenum type, GLsizei stride, const void *pointer)
{
    getMutableGLES1State()->setWeightSize(size);
    vertexAttribPointer(vertexArrayIndex(ClientVertexArrayType::Weight), size,
                        FromGLenum<VertexAttribType>(type), GL_FALSE, stride, pointer);
}

// GL_OES_point_size_array
void Context::pointSizePointer(VertexAttribType type, GLsizei stride, const void *ptr)
{
    vertexAttribPointer(vertexArrayIndex(ClientVertexArrayType::PointSize), 1, type, GL_FALSE,
                        stride, ptr);
}

// GL_OES_query_matrix
GLbitfield Context::queryMatrixx(GLfixed *mantissa, GLint *exponent)
{
    const angle::Mat4 &matrix = mState.gles1().getCurrentMatrix();
    const float *data         = matrix.constData();

    GLbitfield overflow = 0;
    for (size_t i = 0; i < 16; ++i)
    {
        const float value = data[i];
        // 16.16 fixed point can represent [-32768, 32767.99998474121].
        const bool inRange = value >= -32768.0f && value < 32768.0f;
        if (!inRange)
        {
            overflow |= (1u << i);
            mantissa[i] =
                value > 0.0f ? static_cast<GLfixed>(0x7fffffff) : static_cast<GLfixed>(0x80000000);
        }
        else
        {
            mantissa[i] = static_cast<GLfixed>(ConvertFloatToFixed(value));
        }
        exponent[i] = 0;
    }
    return overflow;
}

// GL_OES_texture_cube_map
void Context::getTexGenfv(GLenum coord, GLenum pname, GLfloat *params)
{
    const unsigned int unit = static_cast<unsigned int>(mState.getActiveSampler());
    ANGLE_UNSAFE_TODO(*params) =
        static_cast<GLfloat>(mState.gles1().getTexGenMode(unit));
}

void Context::getTexGeniv(GLenum coord, GLenum pname, GLint *params)
{
    const unsigned int unit = static_cast<unsigned int>(mState.getActiveSampler());
    ANGLE_UNSAFE_TODO(*params) =
        static_cast<GLint>(mState.gles1().getTexGenMode(unit));
}

void Context::getTexGenxv(GLenum coord, GLenum pname, GLfixed *params)
{
    const unsigned int unit = static_cast<unsigned int>(mState.getActiveSampler());
    ANGLE_UNSAFE_TODO(*params) =
        static_cast<GLfixed>(ConvertFloatToFixed(
            static_cast<GLfloat>(mState.gles1().getTexGenMode(unit))));
}

void Context::texGenf(GLenum coord, GLenum pname, GLfloat param)
{
    const unsigned int unit = static_cast<unsigned int>(mState.getActiveSampler());
    getMutableGLES1State()->setTexGenMode(unit, static_cast<GLenum>(static_cast<GLint>(param)));
}

void Context::texGenfv(GLenum coord, GLenum pname, const GLfloat *params)
{
    texGenf(coord, pname, ANGLE_UNSAFE_TODO(params[0]));
}

void Context::texGeni(GLenum coord, GLenum pname, GLint param)
{
    const unsigned int unit = static_cast<unsigned int>(mState.getActiveSampler());
    getMutableGLES1State()->setTexGenMode(unit, static_cast<GLenum>(param));
}

void Context::texGeniv(GLenum coord, GLenum pname, const GLint *params)
{
    texGeni(coord, pname, ANGLE_UNSAFE_TODO(params[0]));
}

void Context::texGenx(GLenum coord, GLenum pname, GLfixed param)
{
    const unsigned int unit = static_cast<unsigned int>(mState.getActiveSampler());
    getMutableGLES1State()->setTexGenMode(
        unit, static_cast<GLenum>(static_cast<GLint>(ConvertFixedToFloat(param))));
}

void Context::texGenxv(GLenum coord, GLenum pname, const GLfixed *params)
{
    texGenx(coord, pname, ANGLE_UNSAFE_TODO(params[0]));
}

int Context::vertexArrayIndex(ClientVertexArrayType type) const
{
    return GLES1Renderer::VertexArrayIndex(type, mState.gles1());
}

// static
int Context::TexCoordArrayIndex(unsigned int unit)
{
    return GLES1Renderer::TexCoordArrayIndex(unit);
}
}  // namespace gl
