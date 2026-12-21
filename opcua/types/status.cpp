#include "opcua/types/status.h"

#include "opcua/base/utf_convert.h"

namespace opcua {

// static
Status Status::FromFullCode(unsigned full_code) {
  Status result(StatusCode::Bad);
  result.full_code_ = full_code;
  return result;
}

namespace {

struct Entry {
  opcua::StatusCode code;
  const char* error_string;
  const wchar_t* localized_error_string;
};

const Entry kEntries[] = {
    {opcua::StatusCode::Good, "Good", L"Операция выполнена успешно"},
    {opcua::StatusCode::Good_Pending, "Good_Pending", L"Операция выполняется"},
    {opcua::StatusCode::Uncertain_StateWasNotChanged,
     "Uncertain_StateWasNotChanged", L"Блокировка не была изменена"},
    {opcua::StatusCode::Bad, "Bad", L"Ошибка"},
    {opcua::StatusCode::Bad_IdentityTokenRejected, "Bad_IdentityTokenRejected",
     L"Неверное имя пользователя или пароль"},
    {opcua::StatusCode::Bad_UserIsAlreadyLoggedOn, "Bad_UserIsAlreadyLoggedOn",
     L"Сессия данного пользователя уже установлена"},
    {opcua::StatusCode::Bad_ProtocolVersionUnsupported,
     "Bad_ProtocolVersionUnsupported", L"Версия протокола не поддерживается"},
    {opcua::StatusCode::Bad_ResourceUnavailable, "Bad_ResourceUnavailable",
     L"В данный момент выполняется другая команда"},
    {opcua::StatusCode::Bad_NodeIdUnknown, "Bad_NodeIdUnknown",
     L"Неправильный идентификатор узла"},
    {opcua::StatusCode::Bad_WrongDeviceId, "Bad_WrongDeviceId",
     L"Неправильный идентификатор устройства"},
    {opcua::StatusCode::Bad_NoCommunication, "Bad_NoCommunication",
     L"Соединение не установлено"},
    {opcua::StatusCode::Bad_SessionClosed, "Bad_SessionClosed",
     L"Сессия разорвана из-за повторного подключения данного пользователя"},
    {opcua::StatusCode::Bad_Timeout, "Bad_Timeout",
     L"Операция прервана по истечении времени ожидания"},
    {opcua::StatusCode::Bad_CantDeleteDependentNode,
     "Bad_CantDeleteDependentNode",
     L"Невозможно удалить объект из-за наличия зависимых объектов"},
    {opcua::StatusCode::Bad_Shutdown, "Bad_Shutdown",
     L"Сессия разорвана из-за остановки сервера"},
    {opcua::StatusCode::Bad_MethodInvalid, "Bad_MethodInvalid",
     L"Команда не поддерживается данным объектом"},
    {opcua::StatusCode::Bad_CantDeleteOwnUser, "Bad_CantDeleteOwnUser",
     L"Невозможно удалить пользователя из открытой им сессии"},
    {opcua::StatusCode::Bad_NodeIdExists, "Bad_NodeIdExists",
     L"Объект с таким идентификатором уже существует"},
    {opcua::StatusCode::Bad_UnsupportedFileVersion,
     "Bad_UnsupportedFileVersion", L"Версия файла не поддерживается"},
    {opcua::StatusCode::Bad_TypeDefinitionInvalid, "Bad_TypeDefinitionInvalid",
     L"Неправильный тип объекта"},
    {opcua::StatusCode::Bad_ParentNodeIdInvalid, "Bad_ParentNodeIdInvalid",
     L"Неправильный идентификатор родительского объекта"},
    {opcua::StatusCode::Bad_SessionIdInvalid, "Bad_SessionIdInvalid",
     L"Авторизация не выполнена"},
    {opcua::StatusCode::Bad_SubscriptionIdInvalid, "Bad_SubscriptionIdInvalid",
     L"Неправильный номер подписки"},
    {opcua::StatusCode::Bad_ContinuationPointInvalid,
     "Bad_ContinuationPointInvalid", L"Неправильный индекс"},
    {opcua::StatusCode::Bad_Iec60870UnknownType, "Bad_IecUnknownType",
     L"Неправильный тип ASDU протокола МЭК-60870"},
    {opcua::StatusCode::Bad_Iec60870UnknownCot, "Bad_IecUnknownCot",
     L"Неправильная причина передачи протокола МЭК-60870"},
    {opcua::StatusCode::Bad_Iec60870UnknownDevice, "Bad_IecUnknownDevice",
     L"Неправильный адрес устройства протокола МЭК-60870"},
    {opcua::StatusCode::Bad_Iec60870UnknownAddress, "Bad_IecUnknownAddress",
     L"Неправильный адрес объекта протокола МЭК-60870"},
    {opcua::StatusCode::Bad_Iec60870UnknownError, "Bad_IecUnknownError",
     L"Ошибка протокола МЭК-60870"},
    {opcua::StatusCode::Bad_InvalidArgument, "Bad_InvalidArgument",
     L"Неправильные аргументы команды"},
    {opcua::StatusCode::Bad_TypeMismatch, "Bad_TypeMismatch",
     L"Невозможно преобразовать строку в значение данного типа"},
    {opcua::StatusCode::Bad_OutOfRange, "Bad_OutOfRange",
     L"Слишком длинная строка"},
    {opcua::StatusCode::Bad_WrongPropertyId, "Bad_WrongPropertyId",
     L"Неправильный атрибут объекта"},
    {opcua::StatusCode::Bad_ReferenceTypeIdInvalid,
     "Bad_ReferenceTypeIdInvalid", L"Неправильный тип ссылки"},
    {opcua::StatusCode::Bad_NodeClassInvalid, "Bad_NodeClassInvalid",
     L"Неправильный класс узла"},
    {opcua::StatusCode::Bad_Iec61850Error, "Bad_Iec61850Error",
     L"Ошибка протокола МЭК-61850"},
    {opcua::StatusCode::Bad_NothingToDo, "Bad_NothingToDo", L"Запрос пуст"},
    {opcua::StatusCode::Bad_BrowseNameInvalid, "Bad_BrowseNameInvalid",
     L"Имя не найдено"},
    {opcua::StatusCode::Bad_BrowseNameDuplicated, "Bad_BrowseNameDuplicated",
     L"Элемент с таким именем уже существует"},
    {opcua::StatusCode::Bad_MonitoredItemIdInvalid,
     "Bad_MonitoredItemIdInvalid", L"Неправильный номер элемента мониторинга"},
    {opcua::StatusCode::Bad_MessageNotAvailable, "Bad_MessageNotAvailable",
     L"Запрошенное сообщение больше недоступно"},
    {opcua::StatusCode::Bad_ApplicationSignatureInvalid,
     "Bad_ApplicationSignatureInvalid", L"Неверная подпись приложения клиента"},
    {opcua::StatusCode::Bad_TooManyOperations, "Bad_TooManyOperations",
     L"Слишком много операций в запросе"},
    {opcua::StatusCode::Bad_TooManyMonitoredItems, "Bad_TooManyMonitoredItems",
     L"Слишком много элементов мониторинга в запросе"},
    {opcua::StatusCode::Bad_TooManySessions, "Bad_TooManySessions",
     L"Достигнуто максимальное число сеансов"},
    {opcua::StatusCode::Bad_IdentityChangeNotSupported,
     "Bad_IdentityChangeNotSupported",
     L"Смена пользователя сеанса не поддерживается"},
    {opcua::StatusCode::Bad_TooManySubscriptions, "Bad_TooManySubscriptions",
     L"Достигнуто максимальное число подписок"},
    {opcua::StatusCode::Bad_TooManyPublishRequests,
     "Bad_TooManyPublishRequests",
     L"Достигнуто максимальное число запросов публикации"},
    {opcua::StatusCode::Bad_ArgumentsMissing, "Bad_ArgumentsMissing",
     L"Не указаны все входные аргументы метода"},
    {opcua::StatusCode::Bad_TooManyArguments, "Bad_TooManyArguments",
     L"Указано слишком много аргументов метода"},
    {opcua::StatusCode::Bad_InternalError, "Bad_InternalError",
     L"Внутренняя ошибка сервера"},
    {opcua::StatusCode::Bad_CertificateHostNameInvalid,
     "Bad_CertificateHostNameInvalid",
     L"Имя узла не совпадает с сертификатом сервера"},
    {opcua::StatusCode::Bad_CertificateUriInvalid, "Bad_CertificateUriInvalid",
     L"URI приложения не совпадает с сертификатом"},
    {opcua::StatusCode::Bad_CertificateUntrusted, "Bad_CertificateUntrusted",
     L"Сертификат не является доверенным"},
    {opcua::StatusCode::Bad_CertificateInvalid, "Bad_CertificateInvalid",
     L"Недопустимый сертификат"},
    {opcua::StatusCode::Bad_SecurityModeInsufficient,
     "Bad_SecurityModeInsufficient",
     L"Операция не разрешена по незащищённому каналу"},
    {opcua::StatusCode::Bad_CertificateTimeInvalid,
     "Bad_CertificateTimeInvalid",
     L"Срок действия сертификата истёк или не наступил"},
    {opcua::StatusCode::Bad_SequenceNumberUnknown, "Bad_SequenceNumberUnknown",
     L"Неизвестный порядковый номер сообщения"},
    {opcua::StatusCode::Bad_TcpEndpointUrlInvalid, "Bad_TcpEndpointUrlInvalid",
     L"Адрес конечной точки не распознан"},
    {opcua::StatusCode::Bad_ServerTooBusy, "Bad_ServerTooBusy",
     L"Сервер перегружен"},
    {opcua::StatusCode::Bad_SequenceNumberInvalid, "Bad_SequenceNumberInvalid",
     L"Нарушен порядок номеров сообщений защищенного канала"},
    {opcua::StatusCode::Bad_NoContinuationPoints, "Bad_NoContinuationPoints",
     L"Исчерпан лимит точек продолжения просмотра"},
    {opcua::StatusCode::Bad_TimestampsToReturnInvalid,
     "Bad_TimestampsToReturnInvalid",
     L"Неправильное значение TimestampsToReturn"},
    {opcua::StatusCode::Bad_ViewIdUnknown, "Bad_ViewIdUnknown",
     L"Неизвестный идентификатор представления"},
    {opcua::StatusCode::Bad_HistoryOperationInvalid,
     "Bad_HistoryOperationInvalid", L"Недопустимые параметры запроса истории"},
    {opcua::StatusCode::Bad_NoSubscription, "Bad_NoSubscription",
     L"Для сессии нет подписок"},
    {opcua::StatusCode::Bad_ServiceUnsupported, "Bad_ServiceUnsupported",
     L"Сервис не поддерживается"},
    {opcua::StatusCode::Bad_UserAccessDenied, "Bad_UserAccessDenied",
     L"Недостаточно прав для выполнения операции"},
    {opcua::StatusCode::Bad_NotSupported, "Bad_NotSupported",
     L"Операция не поддерживается"},
    {opcua::StatusCode::Bad_WaitingForInitialData, "Bad_WaitingForInitialData",
     L"Значение от источника данных ещё не получено"},
    {opcua::StatusCode::Bad_NotWritable, "Bad_NotWritable",
     L"Значение недоступно для записи"},
    {opcua::StatusCode::Bad_InvalidState, "Bad_InvalidState",
     L"Объект в недопустимом для операции состоянии"},
    {opcua::StatusCode::Bad_NotReadable, "Bad_NotReadable",
     L"Значение недоступно для чтения"},
    {opcua::StatusCode::Bad_ResponseTooLarge, "Bad_ResponseTooLarge",
     L"Размер ответа превышает допустимый"},
    {opcua::StatusCode::Bad_IndexRangeInvalid, "Bad_IndexRangeInvalid",
     L"Неправильный диапазон индексов"},
    {opcua::StatusCode::Bad_IndexRangeNoData, "Bad_IndexRangeNoData",
     L"В диапазоне индексов нет данных"},
    {opcua::StatusCode::Bad_IndexRangeDataMismatch,
     "Bad_IndexRangeDataMismatch",
     L"Записываемые данные не соответствуют диапазону индексов"},
    {opcua::StatusCode::Bad_FilterNotAllowed, "Bad_FilterNotAllowed",
     L"Фильтр неприменим к данному атрибуту"},
    {opcua::StatusCode::Bad_DeadbandFilterInvalid, "Bad_DeadbandFilterInvalid",
     L"Неправильная зона нечувствительности"},
    {opcua::StatusCode::Bad_WriteNotSupported, "Bad_WriteNotSupported",
     L"Такая запись не поддерживается"},
};

const Entry* FindEntry(opcua::StatusCode status_code) {
  for (auto& entry : kEntries) {
    if (entry.code == status_code)
      return &entry;
  }
  return nullptr;
}

}  // namespace

const char* ToCString(opcua::StatusCode status_code) {
  if (auto* entry = FindEntry(status_code))
    return entry->error_string;

  return IsGood(status_code) ? "OK" : "Error";
}

std::string ToString(opcua::StatusCode status_code) {
  return std::string{ToCString(status_code)};
}

std::u16string ToString16(opcua::StatusCode status_code) {
  if (auto* entry = FindEntry(status_code))
    return UtfConvert<char16_t>(entry->localized_error_string);

  return IsGood(status_code) ? u"Операция выполнена успешно" : u"Ошибка";
}

std::string ToString(const opcua::Status& status) {
  return ToString(status.code());
}

std::u16string ToString16(const opcua::Status& status) {
  return ToString16(status.code());
}
}  // namespace opcua
