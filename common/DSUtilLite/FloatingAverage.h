/*
 *      Copyright (C) 2010-2021 Hendrik Leppkes
 *      http://www.1f0.de
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#pragma once

#include <assert.h>
#include "DShowUtil.h"

template <class T> class FloatingAverage
{
  public:
    FloatingAverage(unsigned int iNumSamples = 10) { SetNumSamples(iNumSamples); }
    FloatingAverage(const FloatingAverage &) = delete;
    FloatingAverage &operator=(const FloatingAverage &) = delete;

    ~FloatingAverage() { free(m_Samples); }

    void SetNumSamples(unsigned int iNumSamples)
    {
        if (iNumSamples > m_NumSamplesAlloc)
        {
            T *pNew = (T *)realloc(m_Samples, (size_t)iNumSamples * sizeof(T));
            if (!pNew)
                return;
            m_Samples = pNew;
            m_NumSamplesAlloc = iNumSamples;
        }
        if (iNumSamples > m_NumSamples)
            memset(m_Samples + m_NumSamples, 0, sizeof(T) * (iNumSamples - m_NumSamples));
        m_NumSamples = iNumSamples;
        if (m_CurrentSample >= m_NumSamples)
            m_CurrentSample = 0;
    }

    void Sample(T fSample)
    {
        if (m_NumSamples == 0 || !m_Samples)
            return;
        m_Samples[m_CurrentSample] = fSample;
        if (++m_CurrentSample >= m_NumSamples)
        {
            m_CurrentSample = 0;
        }
    }

    T Average() const
    {
        if (m_NumSamples == 0 || !m_Samples)
            return 0;
        T fAverage = 0;
        for (unsigned int i = 0; i < m_NumSamples; ++i)
        {
            fAverage += m_Samples[i] / m_NumSamples;
        }
        return fAverage;
    }

    T Minimum() const
    {
        if (m_NumSamples == 0 || !m_Samples)
            return 0;
        T min = m_Samples[0];
        for (unsigned int i = 1; i < m_NumSamples; ++i)
        {
            if (m_Samples[i] < min)
                min = m_Samples[i];
        }
        return min;
    }

    T AbsMinimum() const
    {
        if (m_NumSamples == 0 || !m_Samples)
            return 0;
        T min = m_Samples[0];
        for (unsigned int i = 1; i < m_NumSamples; ++i)
        {
            if (abs(m_Samples[i]) < abs(min))
                min = m_Samples[i];
        }
        return min;
    }

    T Maximum() const
    {
        if (m_NumSamples == 0 || !m_Samples)
            return 0;
        T max = m_Samples[0];
        for (unsigned int i = 1; i < m_NumSamples; ++i)
        {
            if (m_Samples[i] > max)
                max = m_Samples[i];
        }
        return max;
    }

    T AbsMaximum() const
    {
        if (m_NumSamples == 0 || !m_Samples)
            return 0;
        T max = m_Samples[0];
        for (unsigned int i = 1; i < m_NumSamples; ++i)
        {
            if (abs(m_Samples[i]) > abs(max))
                max = m_Samples[i];
        }
        return max;
    }

    void OffsetValues(T value) const
    {
        for (unsigned int i = 0; i < m_NumSamples; ++i)
        {
            m_Samples[i] += value;
        }
    }

    unsigned int CurrentSample() const { return m_CurrentSample; }

  private:
    T *m_Samples = nullptr;
    unsigned int m_NumSamples = 0;
    unsigned int m_NumSamplesAlloc = 0;
    unsigned int m_CurrentSample = 0;
};
