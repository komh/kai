/*
    Direct Audio Interface for K Audio Interface
    Copyright (C) 2007-2015 by KO Myung-Hun <komh@chollian.net>
    Copyright (C) by Alex Strelnikov
    Copyright (C) 1998 by Andrew Zabolotny <bit@eltech.ru>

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

#include "kai_internal.h"
#include "kai_audiobuffer.h"

#include "kai_dart.h"

#include <string.h>

#ifdef __WATCOMC__
#include <process.h>
#endif

// Currently(Warp4 FixPak #15), MDM.DLL allows only one load per process.
// Otherwise, DosLoadModule() return ERROR_INIT_ROUTINE_FAILED.
// So we should load it only once, and let system free it automatically
// at finish.
#define LET_SYSTEM_FREE_MODULE

// MCI_RELEASEDEVICE is used to release a device instance being used
// exclusively. However, MCI_CLOSE also do it. So, MCI_RELEASEDEVICE is
// redundant if MCI_CLOSE follows.
// In addition, when libkai is used in multimedia sub-system, MCI_RELEASEDEVICE
// in dartClose() is blocked.
#define USE_RELEASEDEVICE   0

// DART need 2 buffers at least to play.
#define DART_MIN_BUFFERS     2

#pragma pack( 4 )
typedef struct DARTINFO
{
    USHORT              usDeviceID;
    BYTE                bSilence;
    BOOL                fShareable;
    USHORT              usLeftVol;
    USHORT              usRightVol;
    PMCI_MIX_BUFFER     pMixBuffers;
    MCI_MIXSETUP_PARMS  MixSetupParms;
    MCI_BUFFER_PARMS    BufferParms;
    ULONG               ulBufferSize;
    ULONG               ulNumBuffers;
    BOOL                fWaitStreamEnd;
    PFNKAICB            pfndicb;
    PVOID               pCBData;
    PKAIAUDIOBUFFER     pbuf;
    TID                 tidFillThread;
    BOOL                fFilling;
    BOOL                fPlaying;
    BOOL                fPaused;
    BOOL                fCompleted;
    SPINLOCK            lockStop;
    HEV                 hevPlayInited;
} DARTINFO, *PDARTINFO;
#pragma pack()

static HMODULE m_hmodMDM = NULLHANDLE;

#define mciSendCommand      m_pfnmciSendCommand
#define mciGetErrorString   m_pfnmciGetErrorString

static DECLARE_PFN( ULONG, APIENTRY, mciSendCommand, ( USHORT, USHORT, ULONG, PVOID, USHORT ));
static DECLARE_PFN( ULONG, APIENTRY, mciGetErrorString, ( ULONG, PSZ, USHORT ));

static APIRET APIENTRY dartDone( VOID );
static APIRET APIENTRY dartOpen( PKAISPEC pks, PHKAI phkai );
static APIRET APIENTRY dartClose( HKAI hkai );
static APIRET APIENTRY dartPlay( HKAI hkai );
static APIRET APIENTRY dartStop( HKAI hkai );
static APIRET APIENTRY dartPause( HKAI hkai );
static APIRET APIENTRY dartResume( HKAI hkai );
#if 0
static APIRET APIENTRY dartGetPos( HKAI hkai );
static APIRET APIENTRY dartSetPos( HKAI hkai, ULONG ulNewPos );
#endif
static APIRET APIENTRY dartError( APIRET rc );
static APIRET APIENTRY dartSetSoundState( HKAI hkai, ULONG ulCh, BOOL fState );
static APIRET APIENTRY dartSetVolume( HKAI hkai, ULONG ulCh, USHORT usVol );
static APIRET APIENTRY dartGetVolume( HKAI hkai, ULONG ulCh );
static APIRET APIENTRY dartChNum( ULONG ulDeviceIndex );
static APIRET APIENTRY dartClearBuffer( HKAI hkai );
static APIRET APIENTRY dartStatus( HKAI hkai );
static APIRET APIENTRY dartGetDefaultIndex( VOID );
static APIRET APIENTRY dartGetCardCount( VOID );
static APIRET APIENTRY dartOSLibGetAudioPDDName( ULONG ulDeviceIndex,
                                                 PSZ pszName, ULONG cbName );
static APIRET APIENTRY dartCapsEx( ULONG ulDeviceIndex, PKAICAPS pkc );
static APIRET APIENTRY dartGetLatency( HKAI hkai );

static VOID freeMDM( VOID )
{
    DosFreeModule( m_hmodMDM );
    m_hmodMDM = NULLHANDLE;
}

static BOOL loadMDM( VOID )
{
    CHAR szFailedName[ 256 ];

    if( m_hmodMDM )
        return TRUE;

    if( DosLoadModule( szFailedName, sizeof( szFailedName ), "MDM", &m_hmodMDM ))
        goto exit_error;

    if( DosQueryProcAddr( m_hmodMDM, 1, NULL, ( PFN * )&mciSendCommand ))
        goto exit_error;

    if( DosQueryProcAddr( m_hmodMDM, 3, NULL, ( PFN * )&mciGetErrorString ))
        goto exit_error;

    return TRUE;

exit_error:
    // In case of this, MDM.DLL is not a MMOS2 DLL.
    freeMDM();

    return FALSE;
}

APIRET APIENTRY _kaiDartInit( PKAIAPIS pkai, PKAICAPS pkc )
{
    if( !loadMDM())
        return KAIE_CANNOT_LOAD_SUB_MODULE;

    pkai->pfnDone          = dartDone;
    pkai->pfnOpen          = dartOpen;
    pkai->pfnClose         = dartClose;
    pkai->pfnPlay          = dartPlay;
    pkai->pfnStop          = dartStop;
    pkai->pfnPause         = dartPause;
    pkai->pfnResume        = dartResume;
    pkai->pfnSetSoundState = dartSetSoundState;
    pkai->pfnSetVolume     = dartSetVolume;
    pkai->pfnGetVolume     = dartGetVolume;
    pkai->pfnClearBuffer   = dartClearBuffer;
    pkai->pfnStatus        = dartStatus;

    pkai->pfnGetDefaultIndex = dartGetDefaultIndex;
    pkai->pfnGetCardCount    = dartGetCardCount;
    pkai->pfnCapsEx          = dartCapsEx;
    pkai->pfnGetLatency      = dartGetLatency;

    dartCapsEx( 0, pkc );

    return KAIE_NO_ERROR;
}

static APIRET APIENTRY dartDone( VOID )
{
#ifndef LET_SYSTEM_FREE_MODULE
    freeMDM();
#endif

    return KAIE_NO_ERROR;
}

static APIRET APIENTRY dartError( APIRET rc )
{
    if( LOUSHORT( rc ))
    {
        CHAR szErrorCode[ 256 ];

        mciGetErrorString( rc, ( PSZ )szErrorCode, sizeof( szErrorCode ));

        dprintf("DART error(%lx):%s", rc, szErrorCode );

        return LOUSHORT( rc );
    }

    return MCIERR_SUCCESS;
}

static APIRET APIENTRY dartStop( HKAI hkai )
{
    PDARTINFO         pdi = ( PDARTINFO )hkai;
    MCI_GENERIC_PARMS GenericParms;
    ULONG             rc;

    /* serialize user calls and callback calls */
    spinLock( &pdi->lockStop );

    if( !pdi->fPlaying )
    {
        spinUnlock( &pdi->lockStop );

        return KAIE_NO_ERROR;
    }

    /* wait for a play thread to finalize */
    while( DosWaitEventSem( pdi->hevPlayInited, SEM_INDEFINITE_WAIT )
           == ERROR_INTERRUPT )
        /* nothing */;

    memset( &GenericParms, 0, sizeof( GenericParms ));

    GenericParms.hwndCallback = 0;

    rc = mciSendCommand( pdi->usDeviceID,
                         MCI_STOP,
                         MCI_WAIT,
                         ( PVOID )&GenericParms,
                         0 );

    if( dartError( rc ))
    {
        spinUnlock( &pdi->lockStop );

        return LOUSHORT( rc );
    }

    STORE( &pdi->fFilling, FALSE );

    bufWriteCancel( pdi->pbuf );
    while( DosWaitThread( &pdi->tidFillThread, DCWW_WAIT ) == ERROR_INTERRUPT )
        /* nothing */;

    bufDestroy( pdi->pbuf );

    STORE( &pdi->fPlaying, FALSE );
    STORE( &pdi->fPaused , FALSE );

    DosCloseEventSem( pdi->hevPlayInited );

    spinUnlock( &pdi->lockStop );

    return KAIE_NO_ERROR;
}

static APIRET APIENTRY dartClearBuffer( HKAI hkai )
{
    PDARTINFO pdi = ( PDARTINFO )hkai;
    int       i;

    bufClear( pdi->pbuf, pdi->bSilence );

    for( i = 0; i < DART_MIN_BUFFERS; i++)
       memset( pdi->pMixBuffers[ i ].pBuffer, pdi->bSilence, pdi->ulBufferSize );

    return KAIE_NO_ERROR;
}

static APIRET APIENTRY dartFreeBuffers( HKAI hkai )
{
    PDARTINFO pdi = ( PDARTINFO )hkai;
    APIRET    rc;

    if( pdi->pMixBuffers == NULL )
        return KAIE_NO_ERROR;

    rc = mciSendCommand( pdi->usDeviceID,
                         MCI_BUFFER,
                         MCI_WAIT | MCI_DEALLOCATE_MEMORY,
                         ( PVOID )&pdi->BufferParms, 0 );
    if( dartError( rc ))
        return LOUSHORT( rc );

    free( pdi->pMixBuffers );
    pdi->pMixBuffers = NULL;

    return KAIE_NO_ERROR;
}

static void dartFillThread( void *arg )
{
    PDARTINFO pdi = arg;
    PVOID pBuffer;
    ULONG ulSize;
    ULONG ulLength;

    do
    {
        bufWriteLock( pdi->pbuf, &pBuffer, &ulSize );

        if( !pdi->fFilling )
            break;

        ulLength = pdi->pfndicb( pdi->pCBData, pBuffer, ulSize );

        bufWriteUnlock( pdi->pbuf, ulLength );
    } while( ulLength == ulSize );
}

static void dartFillMixBuffer( PDARTINFO pdi, PMCI_MIX_BUFFER pMixBuffer )
{
    PVOID pBuffer;
    ULONG ulLength;

    if( bufReadLock( pdi->pbuf, &pBuffer, &ulLength ) == -1 )
    {
        dprintf("DART: buffer underrun!");

        /* fill the whole buffer with silence */
        memset(pMixBuffer->pBuffer, pdi->bSilence, pdi->ulBufferSize );

        return;
    }

    memcpy( pMixBuffer->pBuffer, pBuffer, ulLength );

    bufReadUnlock( pdi->pbuf );

    if( ulLength < pdi->ulBufferSize )
    {
        pMixBuffer->ulFlags = MIX_BUFFER_EOS;
        STORE( &pdi->fWaitStreamEnd, TRUE );

        /* fill the remaining buffer with silence */
        memset(( PCH )pMixBuffer->pBuffer + ulLength, pdi->bSilence,
               pdi->ulBufferSize - ulLength );
    }
}

static LONG APIENTRY MixHandler( ULONG ulStatus, PMCI_MIX_BUFFER pBuffer, ULONG ulFlags )
{
    switch( ulFlags )
    {
        case MIX_STREAM_ERROR | MIX_WRITE_COMPLETE:
            // on error, fill next buffer and continue
        case MIX_WRITE_COMPLETE:
        {
            PDARTINFO pdi = ( PDARTINFO )pBuffer->ulUserParm;

            // If this is the last buffer, stop
            if( pBuffer->ulFlags & MIX_BUFFER_EOS)
            {
                dartStop(( HKAI )pdi );

                STORE( &pdi->fCompleted, TRUE );
            }
            else
            {
                /* In order to flush buffers of DART sub-system correctly,
                   prevent pmixWrite() from being called while issuing
                   MCI_STOP */
                if( spinTryLock( &pdi->lockStop ) == -1 )
                    break;

                if( pdi->fPlaying && !pdi->fWaitStreamEnd )
                {
                    dartFillMixBuffer( pdi, pBuffer );

                    pdi->MixSetupParms.pmixWrite(
                        pdi->MixSetupParms.ulMixHandle, pBuffer, 1 );
                }

                spinUnlock( &pdi->lockStop );
            }
            break;
        }
    }

    return TRUE;
}

static APIRET APIENTRY dartChNum( ULONG ulDeviceIndex )
{
    ULONG               ulDartFlags;
    ULONG               ulChannels;
    MCI_AMP_OPEN_PARMS  AmpOpenParms;
    MCI_GENERIC_PARMS   GenericParms;
    MCI_MIXSETUP_PARMS  MixSetupParms;

    memset( &AmpOpenParms, 0, sizeof( MCI_AMP_OPEN_PARMS ));
    ulDartFlags = MCI_WAIT | MCI_OPEN_TYPE_ID | MCI_OPEN_SHAREABLE;
    AmpOpenParms.usDeviceID = 0;
    AmpOpenParms.pszDeviceType = (PSZ)( MCI_DEVTYPE_AUDIO_AMPMIX |
                                        ( ulDeviceIndex << 16 ));
    if( mciSendCommand( 0, MCI_OPEN, ulDartFlags, ( PVOID )&AmpOpenParms, 0 ))
        return 0;

    ulChannels = 6; // first, try 6 channels
    memset( &MixSetupParms, 0, sizeof( MCI_MIXSETUP_PARMS ));
    MixSetupParms.ulBitsPerSample = 16;
    MixSetupParms.ulSamplesPerSec = 44100;
    MixSetupParms.ulFormatTag = MCI_WAVE_FORMAT_PCM;
    MixSetupParms.ulChannels = ulChannels;
    MixSetupParms.ulFormatMode = MCI_PLAY;
    MixSetupParms.ulDeviceType = MCI_DEVTYPE_WAVEFORM_AUDIO;
    MixSetupParms.pmixEvent = NULL;
    if( mciSendCommand( AmpOpenParms.usDeviceID,
                        MCI_MIXSETUP, MCI_WAIT | MCI_MIXSETUP_INIT,
                        ( PVOID )&MixSetupParms, 0 ))
    {
        ulChannels = 4; // failed. try 4 channels
        MixSetupParms.ulChannels = ulChannels;
        if( mciSendCommand( AmpOpenParms.usDeviceID,
                            MCI_MIXSETUP, MCI_WAIT | MCI_MIXSETUP_INIT,
                            ( PVOID )&MixSetupParms, 0 ))
            ulChannels = 2; // failed again...so, drivers support only 2 channels
    }

    mciSendCommand( AmpOpenParms.usDeviceID,
                    MCI_CLOSE, MCI_WAIT,
                    ( PVOID )&GenericParms, 0 );

    return ulChannels;
}

static APIRET APIENTRY dartOpen( PKAISPEC pks, PHKAI phkai )
{
    PDARTINFO           pdi;
    ULONG               ulDartFlags;
    MCI_AMP_OPEN_PARMS  AmpOpenParms;
    MCI_GENERIC_PARMS   GenericParms;
    APIRET              rc;

    pdi = calloc( 1, sizeof( DARTINFO ));
    if( !pdi )
        return KAIE_NOT_ENOUGH_MEMORY;

    pdi->bSilence = ( pks->ulBitsPerSample == BPS_8 ) ? 0x80 : 0x00;

    pdi->fShareable = pks->fShareable;

    ulDartFlags = MCI_WAIT | MCI_OPEN_TYPE_ID;
    if( pdi->fShareable )
        ulDartFlags |= MCI_OPEN_SHAREABLE;

    memset( &AmpOpenParms, 0, sizeof( MCI_AMP_OPEN_PARMS ));

    AmpOpenParms.usDeviceID = 0;
    AmpOpenParms.pszDeviceType = (PSZ)( MCI_DEVTYPE_AUDIO_AMPMIX |
                                        (( ULONG )pks->usDeviceIndex << 16 ));
    rc = mciSendCommand( 0,
                         MCI_OPEN,
                         ulDartFlags,
                         ( PVOID )&AmpOpenParms,
                         0 );
    if( dartError( rc ))
        goto exit_free;

    pdi->usDeviceID = AmpOpenParms.usDeviceID;

    if( !pdi->fShareable )
    {
        // Grab exclusive rights to device instance (NOT entire device)
        GenericParms.hwndCallback = 0;
        rc = mciSendCommand( pdi->usDeviceID,
                             MCI_ACQUIREDEVICE,
                             MCI_WAIT | MCI_EXCLUSIVE_INSTANCE,
                             ( PVOID )&GenericParms,
                             0 );
        if( dartError( rc ))
            goto exit_close;
    }

    // Setup the mixer for playback of wave data
    memset( &pdi->MixSetupParms, 0, sizeof( MCI_MIXSETUP_PARMS ));

    pdi->MixSetupParms.ulBitsPerSample = pks->ulBitsPerSample;
    pdi->MixSetupParms.ulSamplesPerSec = pks->ulSamplingRate;
    pdi->MixSetupParms.ulFormatTag     = MCI_WAVE_FORMAT_PCM;
    pdi->MixSetupParms.ulChannels      = pks->ulChannels;
    pdi->MixSetupParms.ulFormatMode    = MCI_PLAY;
    pdi->MixSetupParms.ulDeviceType    = MCI_DEVTYPE_WAVEFORM_AUDIO;
    pdi->MixSetupParms.pmixEvent       = ( MIXEREVENT * )MixHandler;

    rc = mciSendCommand( pdi->usDeviceID,
                         MCI_MIXSETUP,
                         MCI_WAIT | MCI_MIXSETUP_INIT,
                         ( PVOID )&pdi->MixSetupParms,
                         0 );

    if( dartError( rc ))
        goto exit_release;

    // Use the suggested buffer number and size provide by the mixer device if 0
    if( pks->ulNumBuffers == 0 )
        pks->ulNumBuffers = pdi->MixSetupParms.ulNumBuffers;

    if( pks->ulNumBuffers < DART_MIN_BUFFERS )
        pks->ulNumBuffers = DART_MIN_BUFFERS;

    if( pks->ulBufferSize == 0 )
        pks->ulBufferSize = pdi->MixSetupParms.ulBufferSize;

    // Allocate mixer buffers
    pdi->pMixBuffers = malloc( sizeof( MCI_MIX_BUFFER ) * DART_MIN_BUFFERS );
    if( !pdi->pMixBuffers )
        goto exit_release;

    // Set up the BufferParms data structure and allocate device buffers
    // from the Amp-Mixer
    pdi->BufferParms.ulStructLength = sizeof( MCI_BUFFER_PARMS );
    pdi->BufferParms.ulNumBuffers   = DART_MIN_BUFFERS;
    pdi->BufferParms.ulBufferSize   = pks->ulBufferSize;
    pdi->BufferParms.pBufList       = pdi->pMixBuffers;

    rc = mciSendCommand( pdi->usDeviceID,
                         MCI_BUFFER,
                         MCI_WAIT | MCI_ALLOCATE_MEMORY,
                         ( PVOID )&pdi->BufferParms,
                         0 );
    if( dartError( rc ))
        goto exit_free_mix_buffers;

    // The mixer possibly changed these values
    pdi->ulNumBuffers = pks->ulNumBuffers;
    pdi->ulBufferSize = pdi->BufferParms.ulBufferSize;

    pdi->pfndicb = pks->pfnCallBack;
    pdi->pCBData = pks->pCallBackData;

    spinLockInit( &pdi->lockStop );

    pks->ulNumBuffers = pdi->ulNumBuffers;
    pks->ulBufferSize = pdi->ulBufferSize;
    pks->bSilence     = pdi->bSilence;

    *phkai = ( HKAI )pdi;

    return KAIE_NO_ERROR;

exit_free_mix_buffers :
    free( pdi->pMixBuffers );

exit_release :
    GenericParms.hwndCallback = 0;

#if USE_RELEASEDEVICE
    if( !pdi->fShareable )
    {
        // Release exclusive rights to device instance (NOT entire device)
        mciSendCommand( pdi->usDeviceID,
                        MCI_RELEASEDEVICE,
                        MCI_WAIT | MCI_RETURN_RESOURCE,
                        ( PVOID )&GenericParms,
                        0 );
    }
#endif

exit_close :
    mciSendCommand( pdi->usDeviceID,
                    MCI_CLOSE,
                    MCI_WAIT,
                    ( PVOID )&GenericParms,
                    0 );

exit_free :
    free( pdi );

    return LOUSHORT( rc );
}

static APIRET APIENTRY dartClose( HKAI hkai )
{
    PDARTINFO           pdi = ( PDARTINFO )hkai;
    MCI_GENERIC_PARMS   GenericParms;
    APIRET              rc;

    dartStop( hkai );
    dartFreeBuffers( hkai );

    GenericParms.hwndCallback = 0;

#if USE_RELEASEDEVICE
    if( !pdi->fShareable )
    {
        // Release exclusive rights to device instance (NOT entire device)
        rc = mciSendCommand( pdi->usDeviceID,
                             MCI_RELEASEDEVICE,
                             MCI_WAIT | MCI_RETURN_RESOURCE,
                             ( PVOID )&GenericParms,
                             0 );
        if( dartError( rc ))
            return LOUSHORT( rc );
    }
#endif

    rc = mciSendCommand( pdi->usDeviceID,
                         MCI_CLOSE,
                         MCI_WAIT,
                         ( PVOID )&GenericParms,
                         0 );
    if( dartError( rc ))
        return LOUSHORT( rc );

    free( pdi );
    pdi = NULL;

    return KAIE_NO_ERROR;
}

// check hkai is inactive
static BOOL isReady( HKAI hkai )
{
    PDARTINFO        pdi = ( PDARTINFO )hkai;
    MCI_STATUS_PARMS StatusParms;
    ULONG            rc;

    memset( &StatusParms, 0, sizeof( MCI_STATUS_PARMS ));
    StatusParms.ulItem = MCI_STATUS_READY;

    rc = mciSendCommand( pdi->usDeviceID,
                         MCI_STATUS,
                         MCI_WAIT | MCI_STATUS_ITEM,
                         ( PVOID )&StatusParms,
                         0 );
    if( dartError( rc ))
        return MCI_FALSE;

    return StatusParms.ulReturn;
}

static void dartPlayThread( void *arg )
{
    PDARTINFO pdi = arg;
    int       i;
    ULONG     rc;

    boostThread();

    pdi->pbuf = bufCreate( pdi->ulNumBuffers, pdi->ulBufferSize );
    if( !pdi->pbuf )
    {
        dprintf("DART: cannot allocate audio buffers!");

        goto exit_error;
    }

    STORE( &pdi->fWaitStreamEnd, FALSE );
    STORE( &pdi->fFilling, TRUE );

    pdi->tidFillThread = _beginthread( dartFillThread, NULL,
                                       THREAD_STACK_SIZE, pdi );
    if( pdi->tidFillThread == -1 )
    {
        dprintf("DART: cannot create a filling thread!");

        bufDestroy( pdi->pbuf );

        goto exit_error;
    }

    // prevent initial buffer-underrun and unnecessary latency
    bufReadWaitFull( pdi->pbuf );

    for( i = 0; i < DART_MIN_BUFFERS; i++ )
    {
        pdi->pMixBuffers[ i ].ulBufferLength = pdi->ulBufferSize;
        pdi->pMixBuffers[ i ].ulFlags = 0;
        pdi->pMixBuffers[ i ].ulUserParm = ( ULONG )pdi;

        dartFillMixBuffer( pdi, &pdi->pMixBuffers[ i ] );

        if( pdi->fWaitStreamEnd )
            break;
    }

    if( i < DART_MIN_BUFFERS )
        i++;

    rc = pdi->MixSetupParms.pmixWrite( pdi->MixSetupParms.ulMixHandle,
                                       pdi->pMixBuffers, i );
    if( dartError( rc ))
    {
        dartStop(( HKAI )pdi );

        goto exit_error;
    }

    DosPostEventSem( pdi->hevPlayInited );

    return;

exit_error:
    STORE( &pdi->fWaitStreamEnd, FALSE );
    STORE( &pdi->fFilling, FALSE );
    STORE( &pdi->fPlaying, FALSE );
    STORE( &pdi->fPaused, FALSE );
    STORE( &pdi->fCompleted, FALSE );

    DosPostEventSem( pdi->hevPlayInited );
    DosCloseEventSem( pdi->hevPlayInited );
}

static APIRET APIENTRY dartPlay( HKAI hkai )
{
    PDARTINFO pdi = ( PDARTINFO )hkai;
    ULONG     ulLatency;
    TID       tid;

    if( pdi->fPlaying )
        return KAIE_NO_ERROR;

    if( !isReady( hkai ))
        return KAIE_NOT_READY;

    if( DosCreateEventSem( NULL, &pdi->hevPlayInited, 0, FALSE ))
        return KAIE_NOT_ENOUGH_MEMORY;

    /* Workaround for dart which does not progress when trying to play
       right after completed */
    ulLatency = _kaiGetPlayLatency();
    if( ulLatency )
        DosSleep( ulLatency );

    STORE( &pdi->fPlaying, TRUE );
    STORE( &pdi->fPaused, FALSE );
    STORE( &pdi->fCompleted, FALSE );

    tid = _beginthread( dartPlayThread, NULL, THREAD_STACK_SIZE, pdi );
    if( tid == -1 )
    {
        STORE( &pdi->fPlaying, FALSE );

        DosPostEventSem( pdi->hevPlayInited );
        DosCloseEventSem( pdi->hevPlayInited );

        return KAIE_NOT_ENOUGH_MEMORY;
    }

    return KAIE_NO_ERROR;
}

static APIRET APIENTRY dartPause( HKAI hkai )
{
    PDARTINFO         pdi = ( PDARTINFO )hkai;
    MCI_GENERIC_PARMS GenericParms;
    ULONG             rc;

    if( !pdi->fPlaying )
        return KAIE_NO_ERROR;

    if( pdi->fPaused )
        return KAIE_NO_ERROR;

    pdi->usLeftVol  = dartGetVolume( hkai, MCI_STATUS_AUDIO_LEFT );
    pdi->usRightVol = dartGetVolume( hkai, MCI_STATUS_AUDIO_RIGHT );

    rc = mciSendCommand( pdi->usDeviceID,
                         MCI_PAUSE,
                         MCI_WAIT,
                         ( PVOID )&GenericParms,
                         0 );
    if( dartError( rc ))
        return LOUSHORT( rc );

    STORE( &pdi->fPaused, TRUE );

    return KAIE_NO_ERROR;
}


static APIRET APIENTRY dartResume( HKAI hkai )
{
    PDARTINFO         pdi = ( PDARTINFO )hkai;
    MCI_GENERIC_PARMS GenericParms;
    ULONG             rc;

    if( !pdi->fPlaying )
        return KAIE_NO_ERROR;

    if( !pdi->fPaused )
        return KAIE_NO_ERROR;

    rc = mciSendCommand( pdi->usDeviceID,
                         MCI_RESUME,
                         MCI_WAIT,
                         ( PVOID )&GenericParms,
                         0 );
    if( dartError( rc ))
        return LOUSHORT( rc );

    STORE( &pdi->fPaused, FALSE );

    // setting volume of channels separately can be failed.
    if( pdi->usLeftVol == pdi->usRightVol )
        dartSetVolume( hkai, MCI_SET_AUDIO_ALL, pdi->usLeftVol );
    else
    {
        dartSetVolume( hkai, MCI_SET_AUDIO_LEFT, pdi->usLeftVol );
        dartSetVolume( hkai, MCI_SET_AUDIO_RIGHT, pdi->usRightVol );
    }

    return KAIE_NO_ERROR;
}

#if 0
static APIRET APIENTRY dartGetPos( HKAI hkai )
{
    PDARTINFO        pdi = ( PDARTINFO )hkai;
    MCI_STATUS_PARMS StatusParms;
    ULONG            rc;

    memset( &StatusParms, 0, sizeof( MCI_STATUS_PARMS ));
    StatusParms.ulItem = MCI_STATUS_POSITION;

    rc = mciSendCommand( pdi->usDeviceID,
                         MCI_STATUS,
                         MCI_WAIT | MCI_STATUS_ITEM,
                         ( PVOID )&StatusParms,
                         0 );
    if( dartError( rc ))
        return 0;

    return StatusParms.ulReturn;
}

static APIRET APIENTRY dartSetPos( HKAI hkai, ULONG ulNewPos )
{
    PDARTINFO       pdi = ( PDARTINFO )hkai;
    MCI_SEEK_PARMS  SeekParms;
    APIRET          rc;

    SeekParms.hwndCallback = 0;
    SeekParms.ulTo = ulNewPos;

    rc = mciSendCommand( pdi->usDeviceID,
                         MCI_SEEK,
                         MCI_WAIT | MCI_TO,
                         ( PVOID )&SeekParms,
                         0 );
    if( dartError( rc ))
        return LOUSHORT( rc );

    return KAIE_NO_ERROR;
}
#endif

static APIRET APIENTRY dartSetSoundState( HKAI hkai, ULONG ulCh, BOOL fState )
{
    PDARTINFO     pdi = ( PDARTINFO )hkai;
    MCI_SET_PARMS SetParms;
    USHORT        usSt;
    ULONG         rc;

    if( fState)
        usSt = MCI_SET_ON;
    else
        usSt = MCI_SET_OFF;

    SetParms.ulAudio = ulCh;

    rc = mciSendCommand( pdi->usDeviceID,
                         MCI_SET,
                         MCI_WAIT | MCI_SET_AUDIO | usSt,
                         ( PVOID)&SetParms, 0 );
    if( dartError( rc ))
        return LOUSHORT( rc );

    return KAIE_NO_ERROR;
}

static APIRET APIENTRY dartSetVolume( HKAI hkai, ULONG ulCh, USHORT usVol )
{
    PDARTINFO     pdi = ( PDARTINFO )hkai;
    MCI_SET_PARMS SetParms;
    ULONG         rc;

    SetParms.ulLevel = usVol;
    SetParms.ulAudio = ulCh;
    rc = mciSendCommand( pdi->usDeviceID,
                         MCI_SET,
                         MCI_WAIT | MCI_SET_AUDIO |
                         MCI_SET_VOLUME,
                         ( PVOID )&SetParms, 0);
    if( dartError( rc ))
        return LOUSHORT( rc );

    return KAIE_NO_ERROR;
}

static APIRET APIENTRY dartGetVolume( HKAI hkai, ULONG ulCh )
{
    PDARTINFO        pdi = ( PDARTINFO )hkai;
    MCI_STATUS_PARMS StatusParms;
    USHORT           usLeft, usRight;
    ULONG            rc;

    memset( &StatusParms, 0, sizeof( MCI_STATUS_PARMS ));
    StatusParms.ulItem = MCI_STATUS_VOLUME;

    rc = mciSendCommand( pdi->usDeviceID,
                         MCI_STATUS,
                         MCI_WAIT | MCI_STATUS_ITEM,
                         ( PVOID )&StatusParms,
                         0 );
    if( dartError( rc ))
        return 0;

    usLeft  = LOUSHORT( StatusParms.ulReturn );
    usRight = HIUSHORT( StatusParms.ulReturn );

    if( ulCh == MCI_STATUS_AUDIO_LEFT )
        return usLeft;
    else if( ulCh == MCI_STATUS_AUDIO_RIGHT )
        return usRight;

    return ( usLeft + usRight ) / 2;
}

static APIRET APIENTRY dartStatus( HKAI hkai )
{
    PDARTINFO pdi = ( PDARTINFO )hkai;
    ULONG     ulStatus = 0;

    if( pdi->fPlaying )
        ulStatus |= KAIS_PLAYING;

    if( pdi->fPaused )
        ulStatus |= KAIS_PAUSED;

    if( pdi->fCompleted )
        ulStatus |= KAIS_COMPLETED;

    return ulStatus;
}

static APIRET APIENTRY dartGetDefaultIndex( VOID )
{
    MCI_SYSINFO_PARMS         sysInfo;
    MCI_SYSINFO_DEFAULTDEVICE defaultDevice;
    MCI_SYSINFO_QUERY_NAME    queryName;

    ULONG rc;

    memset( &sysInfo, 0, sizeof( sysInfo ));
    sysInfo.ulItem       = MCI_SYSINFO_QUERY_DEFAULT;
    sysInfo.pSysInfoParm = &defaultDevice;

    memset( &defaultDevice, 0, sizeof( defaultDevice ));
    defaultDevice.usDeviceType = MCI_DEVTYPE_AUDIO_AMPMIX;

    /* Get the install name of the default device */
    rc = mciSendCommand( 0,
                         MCI_SYSINFO,
                         MCI_WAIT | MCI_SYSINFO_ITEM,
                         &sysInfo,
                         0 );

    if( dartError( rc ))
        return 0;

    sysInfo.ulItem = MCI_SYSINFO_QUERY_NAMES;
    sysInfo.pSysInfoParm = &queryName;

    memset( &queryName, 0, sizeof( queryName ));
    strcpy( queryName.szInstallName, defaultDevice.szInstallName );

    /* Get the device index of the default device */
    rc = mciSendCommand( 0,
                         MCI_SYSINFO,
                         MCI_WAIT | MCI_SYSINFO_ITEM,
                         &sysInfo,
                         0 );

    if( dartError( rc ))
        return 0;

    return queryName.usDeviceOrd;
}

static APIRET APIENTRY dartGetCardCount( VOID )
{
    MCI_SYSINFO_PARMS sysInfo;

    CHAR  szCardCount[ 3 ]; /* 2 digits */
    ULONG rc;

    memset( &sysInfo, 0, sizeof( sysInfo ));

    sysInfo.ulItem       = MCI_SYSINFO_QUANTITY;
    sysInfo.usDeviceType = MCI_DEVTYPE_AUDIO_AMPMIX;
    sysInfo.pszReturn    = szCardCount;
    sysInfo.ulRetSize    = sizeof( szCardCount );

    /* Get the number of installed cards */
    rc = mciSendCommand( 0,
                         MCI_SYSINFO, MCI_WAIT | MCI_SYSINFO_QUANTITY,
                         &sysInfo, 0 );

    if( dartError( rc ))
        return 0;

    return atol( szCardCount );
}

static APIRET APIENTRY dartCapsEx( ULONG ulDeviceIndex, PKAICAPS pkc )
{
    memset( pkc, 0, sizeof( *pkc ));

    pkc->ulMode        = KAIM_DART;
    pkc->ulMaxChannels = dartChNum( ulDeviceIndex );

    dartOSLibGetAudioPDDName( ulDeviceIndex,
                              pkc->szPDDName, sizeof( pkc->szPDDName ));

    return KAIE_NO_ERROR;
}

static APIRET APIENTRY dartGetLatency( HKAI hkai )
{
    PDARTINFO pdi = ( PDARTINFO )hkai;
    ULONG ulBytesPerSample = pdi->MixSetupParms.ulBitsPerSample >> 3;
    APIRET rc = 0;

    /* Mixer buffers latency */
    rc += pdi->BufferParms.ulBufferSize / ulBytesPerSample
          / pdi->MixSetupParms.ulChannels * pdi->BufferParms.ulNumBuffers
          * 1000 / pdi->MixSetupParms.ulSamplesPerSec;

    /* Dart mode buffers latency */
    rc += pdi->ulBufferSize / ulBytesPerSample / pdi->MixSetupParms.ulChannels
          * pdi->ulNumBuffers * 1000 / pdi->MixSetupParms.ulSamplesPerSec;

    return rc;
}

/******************************************************************************/
// OS/2 32-bit program to query the Physical Device Driver name
// for the default MMPM/2 WaveAudio device.  Joe Nord 10-Mar-1999
/******************************************************************************/
static APIRET APIENTRY dartOSLibGetAudioPDDName( ULONG ulDeviceIndex,
                                                 PSZ pszName, ULONG cbName )
{
    ULONG                   ulRC;

    MCI_SYSINFO_PARMS       SysInfo;
    MCI_SYSINFO_LOGDEVICE   SysInfoParm;
    MCI_SYSINFO_QUERY_NAME  QueryNameParm;

    if( !loadMDM())
        return KAIE_CANNOT_LOAD_SUB_MODULE;

    /* 0 means the first device not the default device in
       MCI_SYSINFO_QUERY_NAMES, so convert 0 to the default index by manual */
    if( ulDeviceIndex == 0 )
        ulDeviceIndex = dartGetDefaultIndex();

    memset( &SysInfo, '\0', sizeof( SysInfo ));
    memset( &SysInfoParm, '\0', sizeof( SysInfoParm ));
    memset( &QueryNameParm, '\0', sizeof( QueryNameParm ));

    SysInfo.ulItem       = MCI_SYSINFO_QUERY_NAMES;
    SysInfo.pSysInfoParm = &QueryNameParm;

    QueryNameParm.usDeviceType = MCI_DEVTYPE_AUDIO_AMPMIX;
    QueryNameParm.usDeviceOrd  = ulDeviceIndex;

    ulRC = mciSendCommand( 0,
                           MCI_SYSINFO,
                           MCI_SYSINFO_ITEM | MCI_WAIT,
                           ( PVOID )&SysInfo,
                           0 );
    if( dartError( ulRC ))
        goto exit;

//   printf("Audio:\n install name [%s]\n logical name [%s]\n alias [%s]\n type num: %i\n ord num: %i\n",
//          QueryNameParm.szInstallName,  /*  Device install name. */
//          QueryNameParm.szLogicalName,  /*  Logical device name. */
//          QueryNameParm.szAliasName,    /*  Alias name. */
//          QueryNameParm.usDeviceType,   /*  Device type number. */
//          QueryNameParm.usDeviceOrd);   /*  Device type o */

    // Get PDD associated with our AmpMixer
    // Device name is in pSysInfoParm->szPDDName
    SysInfo.ulItem       = MCI_SYSINFO_QUERY_DRIVER;
    SysInfo.pSysInfoParm = &SysInfoParm;

    strcpy( SysInfoParm.szInstallName, QueryNameParm.szInstallName );

    ulRC = mciSendCommand( 0,
                           MCI_SYSINFO,
                           MCI_SYSINFO_ITEM | MCI_WAIT,
                           ( PVOID )&SysInfo,
                           0 );
    if( dartError( ulRC ))
        goto exit;

//    strncpy( pszName, SysInfoParm.szPDDName, cbName - 1 );
    strncpy( pszName, SysInfoParm.szProductInfo, cbName - 1 );
    pszName[ cbName - 1 ] = '\0';

//    printf("Audio:\n product info [%s]\n\n",SysInfoParm.szProductInfo);
//    printf("Audio:\n inst name [%s]\n version [%s]\n MCD drv [%s]\n VSD drv [%s]\n res name: [%s]\n",
//           SysInfoParm.szInstallName,
//           SysInfoParm.szVersionNumber,
//           SysInfoParm.szMCDDriver,
//           SysInfoParm.szVSDDriver,
//           SysInfoParm.szResourceName);

exit:
#ifndef LET_SYSTEM_FREE_MODULE
    freeMDM();
#endif

    return LOUSHORT( ulRC );
}

