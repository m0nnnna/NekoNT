/*
 * NekoNT: excerpts from the LiberNT kernel Configuration Manager.
 *   PROJECT:     LiberNT Kernel
 *   LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 *   COPYRIGHT:   Copyright 2026 Ahmed ARIF <arif.ing@outlook.com>
 * Lifted verbatim (no edits) from:
 *   ntos/config/cmkeyapi.c      lines 16-67   (CmpKeyNodeNameSize, CmpCopyKeyNodeName, CmpCopyKeyClass)
 *                               lines 98-225  (CmpQueryKeyData)
 *                               lines 531-651 (CmpSetValueKeyNew, CmpSetValueKeyExisting)
 *   ntos/config/cmvaluecache.c  lines 16-43   (CmpValueNameSize, CmpCopyValueName)
 *                               lines 238-474 (CmpGetValueDataFromCache, CmpQueryKeyValueData)
 * Kernel types they need come from shim/cmquery.h.
 */
#include "cmquery.h"

static
USHORT
CmpKeyNodeNameSize(
    _In_ PCM_KEY_NODE Node)
{
    if (Node->Flags & KEY_COMP_NAME)
    {
        return (USHORT)(Node->NameLength * sizeof(WCHAR));
    }

    return Node->NameLength;
}

static
VOID
CmpCopyKeyNodeName(
    _In_ PCM_KEY_NODE Node,
    _Out_writes_bytes_(Size) PWCHAR Buffer,
    _In_ USHORT Size)
{
    if (Node->Flags & KEY_COMP_NAME)
    {
        CmpCopyCompressedName(Buffer, Size, Node->Name, Node->NameLength);
        return;
    }

    RtlCopyMemory(Buffer, Node->Name, Size);
}

/* Copies the class name of a key out of its own cell */
static
ULONG
CmpCopyKeyClass(
    _In_ PHHIVE Hive,
    _In_ PCM_KEY_NODE Node,
    _Out_writes_bytes_(Size) PWCHAR Buffer,
    _In_ ULONG Size)
{
    PCELL_DATA Class;
    ULONG Copied;

    if (Node->Class == HCELL_NIL || Node->ClassLength == 0) return 0;

    Class = (PCELL_DATA)HvGetCell(Hive, Node->Class);
    if (Class == NULL) return 0;

    Copied = min(Size, Node->ClassLength);
    RtlCopyMemory(Buffer, Class->u.KeyString, Copied);

    HvReleaseCell(Hive, Node->Class);
    return Copied;
}

NTSTATUS
NTAPI
CmpQueryKeyData(
    _In_ PHHIVE Hive,
    _In_ PCM_KEY_NODE Node,
    _In_opt_ PCM_KEY_CONTROL_BLOCK Kcb,
    _In_opt_ PVOID Transaction,
    _In_ KEY_INFORMATION_CLASS KeyInformationClass,
    _Out_writes_bytes_opt_(Length) PVOID KeyInformation,
    _In_ ULONG Length,
    _Out_ PULONG ResultLength)
{
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG NameSize;
    ULONG HeaderSize;
    ULONG Required;
    ULONG Copied;

    NameSize = CmpKeyNodeNameSize(Node);
    *ResultLength = 0;

    switch (KeyInformationClass)
    {
        case KeyBasicInformation:
        {
            PKEY_BASIC_INFORMATION Answer = KeyInformation;

            HeaderSize = FIELD_OFFSET(KEY_BASIC_INFORMATION, Name);
            Required = HeaderSize + NameSize;
            *ResultLength = Required;

            if (Length < HeaderSize) return STATUS_BUFFER_TOO_SMALL;

            Answer->LastWriteTime = Node->LastWriteTime;
            Answer->TitleIndex = 0;
            Answer->NameLength = NameSize;

            Copied = min(NameSize, Length - HeaderSize);
            if (Copied != 0) CmpCopyKeyNodeName(Node, Answer->Name, (USHORT)Copied);

            if (Length < Required) Status = STATUS_BUFFER_OVERFLOW;
            break;
        }

        case KeyNodeInformation:
        {
            PKEY_NODE_INFORMATION Answer = KeyInformation;
            ULONG ClassOffset;

            HeaderSize = FIELD_OFFSET(KEY_NODE_INFORMATION, Name);
            ClassOffset = ALIGN_UP_BY(HeaderSize + NameSize, sizeof(ULONG));
            Required = ClassOffset + Node->ClassLength;
            *ResultLength = Required;

            if (Length < HeaderSize) return STATUS_BUFFER_TOO_SMALL;

            Answer->LastWriteTime = Node->LastWriteTime;
            Answer->TitleIndex = 0;
            Answer->ClassOffset = (Node->ClassLength != 0) ? ClassOffset : MAXULONG;
            Answer->ClassLength = Node->ClassLength;
            Answer->NameLength = NameSize;

            Copied = min(NameSize, Length - HeaderSize);
            if (Copied != 0) CmpCopyKeyNodeName(Node, Answer->Name, (USHORT)Copied);

            if (Length < Required) Status = STATUS_BUFFER_OVERFLOW;

            if (Length > ClassOffset)
            {
                CmpCopyKeyClass(Hive,
                                Node,
                                (PWCHAR)((PUCHAR)KeyInformation + ClassOffset),
                                Length - ClassOffset);
            }

            break;
        }

        case KeyFullInformation:
        {
            PKEY_FULL_INFORMATION Answer = KeyInformation;
            ULONG ClassOffset;

            HeaderSize = FIELD_OFFSET(KEY_FULL_INFORMATION, Class);
            ClassOffset = HeaderSize;
            Required = ClassOffset + Node->ClassLength;
            *ResultLength = Required;

            if (Length < HeaderSize) return STATUS_BUFFER_TOO_SMALL;

            Answer->LastWriteTime = Node->LastWriteTime;
            Answer->TitleIndex = 0;
            Answer->ClassOffset = (Node->ClassLength != 0) ? ClassOffset : MAXULONG;
            Answer->ClassLength = Node->ClassLength;
            Answer->SubKeys = Node->SubKeyCounts[Stable] +
                              Node->SubKeyCounts[Volatile];
            Answer->MaxNameLen = Node->MaxNameLen;
            Answer->MaxClassLen = Node->MaxClassLen;
            Answer->Values = Node->ValueList.Count;
            if (Kcb != NULL)
            {
                CmpTransAdjustKeyCounts(Kcb,
                                        Transaction,
                                        &Answer->SubKeys,
                                        &Answer->Values);
            }
            Answer->MaxValueNameLen = Node->MaxValueNameLen;
            Answer->MaxValueDataLen = Node->MaxValueDataLen;

            if (Length < Required) Status = STATUS_BUFFER_OVERFLOW;

            if (Length > ClassOffset)
            {
                CmpCopyKeyClass(Hive,
                                Node,
                                Answer->Class,
                                Length - ClassOffset);
            }

            break;
        }

        default:
            return STATUS_INVALID_PARAMETER;
    }

    return Status;
}

/*
 * A value of four bytes or fewer lives inside its own cell instead of getting
 * a data cell of its own, which is what the special size bit marks.
 */
NTSTATUS
NTAPI
CmpSetValueKeyNew(
    _In_ PHHIVE Hive,
    _In_ PCM_KEY_NODE Parent,
    _In_ PUNICODE_STRING ValueName,
    _In_ ULONG Index,
    _In_ ULONG Type,
    _In_reads_bytes_opt_(DataSize) PVOID Data,
    _In_ ULONG DataSize,
    _In_ HSTORAGE_TYPE StorageType,
    _In_ ULONG SmallData)
{
    PCM_KEY_VALUE Value;
    HCELL_INDEX ValueCell;
    NTSTATUS Status;
    USHORT NameSize;

    /* The list is rewritten in its own cell or moved out of it, so it changes either way */
    if (Parent->ValueList.Count != 0 &&
        !HvMarkCellDirty(Hive, Parent->ValueList.List, FALSE))
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NameSize = CmpNameSize(Hive, ValueName);

    ValueCell = HvAllocateCell(Hive,
                               FIELD_OFFSET(CM_KEY_VALUE, Name) + NameSize,
                               StorageType,
                               HCELL_NIL);
    if (ValueCell == HCELL_NIL) return STATUS_INSUFFICIENT_RESOURCES;

    Value = (PCM_KEY_VALUE)HvGetCell(Hive, ValueCell);
    if (Value == NULL)
    {
        HvFreeCell(Hive, ValueCell);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Value->Signature = CM_KEY_VALUE_SIGNATURE;
    Value->Type = Type;
    Value->Flags = 0;
    Value->Spare = 0;
    Value->NameLength = CmpCopyName(Hive, Value->Name, ValueName);
    if (Value->NameLength < ValueName->Length) Value->Flags |= VALUE_COMP_NAME;

    Value->DataLength = CM_KEY_VALUE_SPECIAL_SIZE;
    Value->Data = HCELL_NIL;
    HvReleaseCell(Hive, ValueCell);

    Status = CmpWriteValueData(Hive,
                               StorageType,
                               ValueCell,
                               Type,
                               Data,
                               DataSize,
                               SmallData);
    if (!NT_SUCCESS(Status))
    {
        HvFreeCell(Hive, ValueCell);
        return Status;
    }

    Status = CmpAddValueToList(Hive,
                               ValueCell,
                               Index,
                               StorageType,
                               &Parent->ValueList);
    if (!NT_SUCCESS(Status))
    {
        CmpFreeValue(Hive, ValueCell);
        return Status;
    }

    return STATUS_SUCCESS;
}

NTSTATUS
NTAPI
CmpSetValueKeyExisting(
    _In_ PHHIVE Hive,
    _In_ HCELL_INDEX OldChild,
    _In_ PCM_KEY_VALUE Value,
    _In_ ULONG Type,
    _In_reads_bytes_opt_(DataSize) PVOID Data,
    _In_ ULONG DataSize,
    _In_ HSTORAGE_TYPE StorageType,
    _In_ ULONG TempData)
{
    if (!HvMarkCellDirty(Hive, OldChild, FALSE))
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (CmpIsKeyValueBig(Hive, Value->DataLength))
    {
        if (!CmpMarkBigValueDataDirty(Hive, Value->Data))
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    else if (!CmpMarkValueDataDirty(Hive, Value))
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    CmpReleaseValueData(Hive, OldChild);

    return CmpWriteValueData(Hive,
                             StorageType,
                             OldChild,
                             Type,
                             Data,
                             DataSize,
                             TempData);
}

static
USHORT
CmpValueNameSize(
    _In_ PCM_KEY_VALUE Value)
{
    if (Value->Flags & VALUE_COMP_NAME)
    {
        return (USHORT)(Value->NameLength * sizeof(WCHAR));
    }

    return Value->NameLength;
}

static
VOID
CmpCopyValueName(
    _In_ PCM_KEY_VALUE Value,
    _Out_writes_bytes_(Size) PWCHAR Buffer,
    _In_ USHORT Size)
{
    if (Value->Flags & VALUE_COMP_NAME)
    {
        CmpCopyCompressedName(Buffer, Size, Value->Name, Value->NameLength);
        return;
    }

    RtlCopyMemory(Buffer, Value->Name, Size);
}

VALUE_SEARCH_RETURN_TYPE
NTAPI
CmpGetValueDataFromCache(
    _In_ PCM_KEY_CONTROL_BLOCK Kcb,
    _In_ PCM_CACHED_VALUE *CachedValue,
    _In_ PCELL_DATA ValueKey,
    _In_ BOOLEAN ValueIsCached,
    _Out_ PVOID *DataPointer,
    _Out_ PBOOLEAN Allocated,
    _Out_ PHCELL_INDEX CellToRelease)
{
    PCM_KEY_VALUE Value = (PCM_KEY_VALUE)ValueKey;
    ULONG Length;

    UNREFERENCED_PARAMETER(CachedValue);
    UNREFERENCED_PARAMETER(ValueIsCached);

    *DataPointer = NULL;
    *Allocated = FALSE;
    *CellToRelease = HCELL_NIL;

    if (!CmpReadValueData(Kcb->KeyHive,
                          Value,
                          &Length,
                          DataPointer,
                          Allocated,
                          CellToRelease))
    {
        return SearchFail;
    }

    return SearchSuccess;
}

/*
 * Writes one value out in the shape the information class asks for. A buffer
 * too small for the fixed part gets nothing and STATUS_BUFFER_TOO_SMALL; one
 * that holds the fixed part but not the whole answer is filled as far as it
 * goes and told STATUS_BUFFER_OVERFLOW.
 */
VALUE_SEARCH_RETURN_TYPE
NTAPI
CmpQueryKeyValueData(
    _In_ PCM_KEY_CONTROL_BLOCK Kcb,
    _In_ PCM_CACHED_VALUE *CachedValue,
    _In_ PCM_KEY_VALUE ValueKey,
    _In_ BOOLEAN ValueIsCached,
    _In_ KEY_VALUE_INFORMATION_CLASS KeyValueInformationClass,
    _Out_writes_bytes_opt_(Length) PVOID KeyValueInformation,
    _In_ ULONG Length,
    _Out_ PULONG ResultLength,
    _Out_ PNTSTATUS Status)
{
    HCELL_INDEX CellToRelease = HCELL_NIL;
    BOOLEAN Allocated = FALSE;
    PVOID Data = NULL;
    ULONG DataLength;
    ULONG NameSize;
    ULONG HeaderSize;
    ULONG DataOffset;
    ULONG Required;
    ULONG Copied;
    ULONG Align;

    NameSize = CmpValueNameSize(ValueKey);
    CmpIsKeyValueSmall(&DataLength, ValueKey->DataLength);

    *Status = STATUS_SUCCESS;
    *ResultLength = 0;

    switch (KeyValueInformationClass)
    {
        case KeyValueBasicInformation:
        {
            PKEY_VALUE_BASIC_INFORMATION Answer = KeyValueInformation;

            HeaderSize = FIELD_OFFSET(KEY_VALUE_BASIC_INFORMATION, Name);
            Required = HeaderSize + NameSize;
            *ResultLength = Required;

            if (Length < HeaderSize)
            {
                *Status = STATUS_BUFFER_TOO_SMALL;
                return SearchSuccess;
            }

            Answer->TitleIndex = 0;
            Answer->Type = ValueKey->Type;
            Answer->NameLength = NameSize;

            Copied = min(NameSize, Length - HeaderSize);
            if (Copied != 0) CmpCopyValueName(ValueKey, Answer->Name, (USHORT)Copied);

            if (Length < Required) *Status = STATUS_BUFFER_OVERFLOW;
            return SearchSuccess;
        }

        case KeyValueFullInformation:
        case KeyValueFullInformationAlign64:
        {
            PKEY_VALUE_FULL_INFORMATION Answer = KeyValueInformation;

            Align = (KeyValueInformationClass == KeyValueFullInformationAlign64)
                        ? sizeof(ULONGLONG) : sizeof(ULONG);

            HeaderSize = FIELD_OFFSET(KEY_VALUE_FULL_INFORMATION, Name);
            DataOffset = ALIGN_UP_BY(HeaderSize + NameSize, Align);
            Required = DataOffset + DataLength;
            *ResultLength = Required;

            if (Length < HeaderSize)
            {
                *Status = STATUS_BUFFER_TOO_SMALL;
                return SearchSuccess;
            }

            Answer->TitleIndex = 0;
            Answer->Type = ValueKey->Type;
            Answer->NameLength = NameSize;
            Answer->DataOffset = DataOffset;
            Answer->DataLength = DataLength;

            Copied = min(NameSize, Length - HeaderSize);
            if (Copied != 0) CmpCopyValueName(ValueKey, Answer->Name, (USHORT)Copied);

            if (Length < Required)
            {
                *Status = STATUS_BUFFER_OVERFLOW;
                if (Length <= DataOffset) return SearchSuccess;
            }

            if (DataLength == 0) return SearchSuccess;

            if (CmpGetValueDataFromCache(Kcb,
                                         CachedValue,
                                         (PCELL_DATA)ValueKey,
                                         ValueIsCached,
                                         &Data,
                                         &Allocated,
                                         &CellToRelease) != SearchSuccess)
            {
                *Status = STATUS_INSUFFICIENT_RESOURCES;
                return SearchSuccess;
            }

            Copied = min(DataLength, Length - DataOffset);
            RtlCopyMemory((PUCHAR)KeyValueInformation + DataOffset,
                          Data,
                          Copied);
            break;
        }

        case KeyValuePartialInformation:
        {
            PKEY_VALUE_PARTIAL_INFORMATION Answer = KeyValueInformation;

            HeaderSize = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data);
            Required = HeaderSize + DataLength;
            *ResultLength = Required;

            if (Length < HeaderSize)
            {
                *Status = STATUS_BUFFER_TOO_SMALL;
                return SearchSuccess;
            }

            Answer->TitleIndex = 0;
            Answer->Type = ValueKey->Type;
            Answer->DataLength = DataLength;

            if (Length < Required) *Status = STATUS_BUFFER_OVERFLOW;
            if (DataLength == 0) return SearchSuccess;

            if (CmpGetValueDataFromCache(Kcb,
                                         CachedValue,
                                         (PCELL_DATA)ValueKey,
                                         ValueIsCached,
                                         &Data,
                                         &Allocated,
                                         &CellToRelease) != SearchSuccess)
            {
                *Status = STATUS_INSUFFICIENT_RESOURCES;
                return SearchSuccess;
            }

            Copied = min(DataLength, Length - HeaderSize);
            RtlCopyMemory(Answer->Data, Data, Copied);
            break;
        }

        case KeyValuePartialInformationAlign64:
        {
            PKEY_VALUE_PARTIAL_INFORMATION_ALIGN64 Answer = KeyValueInformation;

            HeaderSize = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION_ALIGN64, Data);
            Required = HeaderSize + DataLength;
            *ResultLength = Required;

            if (Length < HeaderSize)
            {
                *Status = STATUS_BUFFER_TOO_SMALL;
                return SearchSuccess;
            }

            Answer->Type = ValueKey->Type;
            Answer->DataLength = DataLength;

            if (Length < Required) *Status = STATUS_BUFFER_OVERFLOW;
            if (DataLength == 0) return SearchSuccess;

            if (CmpGetValueDataFromCache(Kcb,
                                         CachedValue,
                                         (PCELL_DATA)ValueKey,
                                         ValueIsCached,
                                         &Data,
                                         &Allocated,
                                         &CellToRelease) != SearchSuccess)
            {
                *Status = STATUS_INSUFFICIENT_RESOURCES;
                return SearchSuccess;
            }

            Copied = min(DataLength, Length - HeaderSize);
            RtlCopyMemory(Answer->Data, Data, Copied);
            break;
        }

        default:
            *Status = STATUS_INVALID_PARAMETER;
            return SearchSuccess;
    }

    if (Allocated) ExFreePool(Data);
    if (CellToRelease != HCELL_NIL) HvReleaseCell(Kcb->KeyHive, CellToRelease);

    return SearchSuccess;
}
