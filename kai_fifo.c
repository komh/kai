/*
    FIFO for K Audio Interface
    Copyright (C) 2026 by KO Myung-Hun <komh78@gmail.com>

    This library is free software; you can redistribute it and/or
    modify it under the terms of the GNU Library General Public
    License as published by the Free Software Foundation; either
    version 2 of the License, or (at your option) any later version.

    This library is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
    Library General Public License for more details.

    You should have received a copy of the GNU Library General Public
    License along with this library; if not, write to the Free
    Software Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
*/

#define INCL_DOS
#define INCL_DOSERRORS
#include <os2.h>

#include "kai_internal.h"

#include <string.h>

typedef struct FIFO
{
    PVOID pBuffer;
    ULONG ulCapacity;
    ULONG ulElements;
    ULONG ulReadPos;
    ULONG ulWritePos;
    ULONG ulElementSize;
    ULONG ulFlags;

    HMTX hevLock;
    HEV hevRead;
    HEV hevWrite;
} FIFO, *PFIFO;

#define FIFO_LOCK( f )                                                      \
    while( DosRequestMutexSem(( f )->hevLock, SEM_INDEFINITE_WAIT )         \
                == ERROR_INTERRUPT )                                        \
        /* nothing */

#define FIFO_UNLOCK( f ) DosReleaseMutexSem(( f )->hevLock )

#define FIFO_SEM_POST( s ) DosPostEventSem(( s ))

#define FIFO_SEM_WAIT( s )                                                  \
    do {                                                                    \
        ULONG rc;                                                           \
        while(( rc = DosWaitEventSem(( s ), SEM_INDEFINITE_WAIT ))          \
                    == ERROR_INTERRUPT )                                    \
            /* nothing */;                                                  \
        if( rc == 0 )                                                       \
            DosResetEventSem(( s ), &rc );                                  \
    } while( 0 )

APIRET DLLEXPORT APIENTRY kaiFifoCreate( PHKAIFIFO phkf, ULONG ulCapacity,
                                         ULONG ulElementSize, ULONG ulFlags )
{
    PFIFO pFifo;

    if( ulElementSize == 0
        || ( ulFlags & ~( KAIFIFO_BLOCKING | KAIFIFO_EXPANDABLE )) != 0 )
        return KAIE_INVALID_PARAMETER;

    pFifo = calloc( 1, sizeof( *pFifo ));
    if( pFifo == NULL )
        return KAIE_NOT_ENOUGH_MEMORY;

    pFifo->pBuffer = malloc( ulCapacity * ulElementSize );
    if( pFifo->pBuffer == NULL )
    {
        free( pFifo );

        return KAIE_NOT_ENOUGH_MEMORY;
    }

    pFifo->ulCapacity = ulCapacity;
    pFifo->ulElementSize = ulElementSize;
    pFifo->ulFlags = ulFlags;

    if( DosCreateMutexSem( NULL, &pFifo->hevLock, 0, FALSE ) != 0
        || DosCreateEventSem( NULL, &pFifo->hevRead, 0, FALSE ) != 0
        || DosCreateEventSem( NULL, &pFifo->hevWrite, 0, FALSE ))
    {
        kaiFifoDestroy(( HKAIFIFO )pFifo );

        return KAIE_NOT_ENOUGH_MEMORY;
    }

    *phkf = ( HKAIFIFO )pFifo;

    return KAIE_NO_ERROR;
}

APIRET DLLEXPORT APIENTRY kaiFifoDestroy( HKAIFIFO hkf )
{
    PFIFO pFifo = ( PFIFO  )hkf;

    DosCloseEventSem( pFifo->hevWrite );
    DosCloseEventSem( pFifo->hevRead );
    DosCloseMutexSem( pFifo->hevLock );

    free( pFifo->pBuffer );
    free( pFifo );

    return 0;
}

static ULONG fifoReadInternal( PFIFO pFifo, PVOID pBuffer, ULONG ulElements )
{
    char *buf = pBuffer;
    ULONG ulRemElements = 0;

    if( ulElements > pFifo->ulElements )
        ulElements = pFifo->ulElements;

    if( ulElements == 0 )
        return 0;

    if( pFifo->ulReadPos + ulElements > pFifo->ulCapacity )
    {
        ulRemElements = pFifo->ulReadPos + ulElements - pFifo->ulCapacity;
        ulElements = pFifo->ulCapacity - pFifo->ulReadPos;
    }

    memcpy( buf,
            ( char * )pFifo->pBuffer + pFifo->ulReadPos * pFifo->ulElementSize,
            ulElements * pFifo->ulElementSize );

    if( ulRemElements > 0 )
        memcpy( buf + ulElements * pFifo->ulElementSize, pFifo->pBuffer,
                ulRemElements * pFifo->ulElementSize );

    ulElements += ulRemElements;
    pFifo->ulElements -= ulElements;
    pFifo->ulReadPos = ( pFifo->ulReadPos + ulElements ) % pFifo->ulCapacity;

    return ulElements;
}

APIRET DLLEXPORT APIENTRY kaiFifoRead( HKAIFIFO hkf, PVOID pBuffer,
                                       ULONG ulElements )
{
    PFIFO pFifo = ( PFIFO  )hkf;

    ULONG ulElms = 0;

    FIFO_LOCK( pFifo );

    for(;;)
    {
        ulElms += fifoReadInternal( pFifo, pBuffer, ulElements - ulElms );
        FIFO_SEM_POST( pFifo->hevWrite );

        if(( pFifo->ulFlags & KAIFIFO_BLOCKING ) && ulElms < ulElements )
        {
            FIFO_UNLOCK( pFifo );
            FIFO_SEM_WAIT( pFifo->hevRead );
            FIFO_LOCK( pFifo );
        }
        else
            break;
    }

    FIFO_UNLOCK( pFifo );

    return ulElms;
}

static char *fifoReallocBuffer( PFIFO pFifo, ULONG ulNewCapacity )
{
    PVOID pNewBuffer;
    ULONG ulSavedElements;

    pNewBuffer = malloc( ulNewCapacity * pFifo->ulElementSize );
    if( pNewBuffer == NULL )
        return NULL;

    ulSavedElements = pFifo->ulElements;
    fifoReadInternal( pFifo, pNewBuffer, pFifo->ulElements );

    free( pFifo->pBuffer );
    pFifo->pBuffer = pNewBuffer;
    pFifo->ulCapacity = ulNewCapacity;
    pFifo->ulElements = ulSavedElements;
    pFifo->ulReadPos = 0;
    pFifo->ulWritePos = pFifo->ulElements;

    return pNewBuffer;
}

static ULONG fifoWriteInternal( PFIFO pFifo, PVOID pBuffer, ULONG ulElements )
{
    const char *buf = pBuffer;
    ULONG ulRemElements = 0;

    if( pFifo->ulElements + ulElements > pFifo->ulCapacity )
        ulElements = pFifo->ulCapacity - pFifo->ulElements;

    if( ulElements == 0 )
        return 0;

    if( pFifo->ulWritePos + ulElements > pFifo->ulCapacity )
    {
        ulRemElements = pFifo->ulWritePos + ulElements - pFifo->ulCapacity;
        ulElements = pFifo->ulCapacity - pFifo->ulWritePos;
    }

    memcpy(( char * )pFifo->pBuffer + pFifo->ulWritePos * pFifo->ulElementSize,
           buf, ulElements * pFifo->ulElementSize );

    if( ulRemElements > 0 )
        memcpy( pFifo->pBuffer, buf + ulElements * pFifo->ulElementSize,
                ulRemElements * pFifo->ulElementSize );

    ulElements += ulRemElements;
    pFifo->ulElements += ulElements;
    pFifo->ulWritePos = ( pFifo->ulWritePos + ulElements ) % pFifo->ulCapacity;

    return ulElements;
}

APIRET DLLEXPORT APIENTRY kaiFifoWrite( HKAIFIFO hkf, PVOID pBuffer,
                                        ULONG ulElements )
{
    PFIFO pFifo = ( PFIFO  )hkf;

    ULONG ulElms = 0;

    FIFO_LOCK( pFifo );

    if(( pFifo->ulFlags & KAIFIFO_EXPANDABLE )
        && pFifo->ulElements + ulElements > pFifo->ulCapacity )
    {
        ULONG ulNewCapacity = pFifo->ulCapacity << 1;
        ULONG ulNewElements = ulElements + pFifo->ulElements;

        if( ulNewCapacity == 0 )
            ulNewCapacity = 1;

        while( ulNewCapacity < ulNewElements )
            ulNewCapacity <<= 1;

        if( fifoReallocBuffer( pFifo, ulNewCapacity ) == NULL )
        {
            FIFO_UNLOCK( pFifo );

            return KAIE_NOT_ENOUGH_MEMORY;
        }
    }

    for(;;)
    {
        ulElms += fifoWriteInternal( pFifo, pBuffer, ulElements - ulElms );
        FIFO_SEM_POST( pFifo->hevRead );

        if(( pFifo->ulFlags & KAIFIFO_BLOCKING ) && ulElms < ulElements )
        {
            FIFO_UNLOCK( pFifo );
            FIFO_SEM_WAIT( pFifo->hevWrite );
            FIFO_LOCK( pFifo );
        }
        else
            break;
    }

    FIFO_UNLOCK( pFifo );

    return ulElms;
}

APIRET DLLEXPORT APIENTRY kaiFifoClear( HKAIFIFO hkf )
{
    PFIFO pFifo = ( PFIFO  )hkf;

    FIFO_LOCK( pFifo );

    pFifo->ulElements = 0;
    pFifo->ulReadPos = 0;
    pFifo->ulWritePos = 0;

    FIFO_UNLOCK( pFifo );

    return KAIE_NO_ERROR;
}

APIRET DLLEXPORT APIENTRY kaiFifoShrink( HKAIFIFO hkf )
{
    PFIFO pFifo = ( PFIFO  )hkf;

    ULONG ulCapacity;

    FIFO_LOCK( pFifo );

    if( pFifo->ulElements == pFifo->ulCapacity )
    {
        FIFO_UNLOCK( pFifo );

        return 0;
    }

    if( fifoReallocBuffer( pFifo, pFifo->ulElements ) == NULL )
    {
        FIFO_UNLOCK( pFifo );

        return KAIE_NOT_ENOUGH_MEMORY;
    }

    ulCapacity = pFifo->ulCapacity;

    FIFO_UNLOCK( pFifo );

    return ulCapacity;
}

APIRET DLLEXPORT APIENTRY kaiFifoCapacity( HKAIFIFO hkf )
{
    PFIFO pFifo = ( PFIFO  )hkf;

    ULONG ulCapacity;

    FIFO_LOCK( pFifo );

    ulCapacity = pFifo->ulCapacity;

    FIFO_UNLOCK( pFifo );

    return ulCapacity;
}

APIRET DLLEXPORT APIENTRY kaiFifoElements( HKAIFIFO hkf )
{
    PFIFO pFifo = ( PFIFO  )hkf;

    ULONG ulElements;

    FIFO_LOCK( pFifo );

    ulElements = pFifo->ulElements;

    FIFO_UNLOCK( pFifo );

    return ulElements;
}

APIRET DLLEXPORT APIENTRY kaiFifoElementSize( HKAIFIFO hkf )
{
    PFIFO pFifo = ( PFIFO  )hkf;

    ULONG ulElementSize;

    FIFO_LOCK( pFifo );

    ulElementSize = pFifo->ulElementSize;

    FIFO_UNLOCK( pFifo );

    return ulElementSize;
}

APIRET DLLEXPORT APIENTRY kaiFifoSpaces( HKAIFIFO hkf )
{
    PFIFO pFifo = ( PFIFO  )hkf;

    ULONG ulSpaces;

    FIFO_LOCK( pFifo );

    ulSpaces = pFifo->ulCapacity - pFifo->ulElements;

    FIFO_UNLOCK( pFifo );

    return ulSpaces;
}
