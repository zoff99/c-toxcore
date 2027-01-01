 Tox MessageV2
 =============

proposal to replace current text messages with filetransfers (which are basically multipart messages)

prerequisites:
--------------
- [x] filetransfers need to be "round robin" (now only 1 filetransfer is active until done or canceled or paused)
- [x] filetransfers of new types (TOX_FILE_KIND_MESSAGEV2_*) shall be autoaccepted in toxcore
- [ ] filetransfers of new types (TOX_FILE_KIND_MESSAGEV2_*) shall ignore PAUSE in toxcore
- [ ] filetransfers of new types (TOX_FILE_KIND_MESSAGEV2_*) shall be autocanceled after 5 minutes, if not accepted
- [ ] filetransfers of new types (TOX_FILE_KIND_MESSAGEV2_*) shall be autocanceled after 10 minutes, if not completed or canceled
- [ ] clients shall sort MessageV2 by "create ts" and "create ts ms"


new filetransfer type:
----------------------

TOX_FILE_KIND_MESSAGEV2_SEND
sending of a textmessage

filename shall be 'messagev2.txt'

## raw data:

```
what           |Length     | Contents
----------------------------------------------------------------
msg id         |32         | *uint8_t hash (what hash function?) to uniquely identify the message
create ts      |4          | uint32_t unixtimestamp in UTC of local clock (NTP time if poosible -> client?)
               |           | when the user typed the message
create ts ms   |2          | uint16_t unixtimestamp ms part
msg txt        |[0, 4096]  | Message as a UTF8 byte string
 4096 = TOX_MESSAGEV2_MAX_TEXT_LENGTH
```


new filetransfer type:
----------------------

TOX_FILE_KIND_MESSAGEV2_ANSWER
since its not certain for the sender that the filetransfer has really completed on the receiver.
this is the replacement for message receipts.

filename shall be 'messagev2ack.txt'

## raw data:

```
what        |Length   | Contents
----------------------------------------------------------------
msg id      |32       | *uint8_t hash (what hash function?) to uniquely identify the message
            |         | the answer is for
ts          |4        | uint32_t unixtimestamp in UTC of local clock (NTP time if poosible -> client?)
            |         | when the message was received
ts ms       |2        | uint16_t unixtimestamp ms part
```



new filetransfer type:
----------------------

TOX_FILE_KIND_MESSAGEV2_ALTER
correct or delete an already sent message

filename shall be 'messagev2alter.txt'

## raw data:

```
what        |Length     | Contents
----------------------------------------------------------------
msg id      |32         | *uint8_t hash (what hash function?) to uniquely identify the message
alter ts    |4          | uint32_t unixtimestamp in UTC of local clock (NTP time if poosible -> client?)
            |           | when the user typed the message
alter ts ms |2          | uint16_t unixtimestamp ms part
alter type  |1          | uint8_t values: 0 -> delete message, 1 -> change text, 2 -> reaction
alter id    |32         | *uint8_t hash to identify the message to alter/delete
msg txt     |[0, 4096]  | Altered Message as a UTF8 byte string or 0 length on delete
 4096 = TOX_MESSAGEV2_MAX_TEXT_LENGTH
```

a reaction (alter type 2) has this after the alter id:

```
what        |Length     | Contents
----------------------------------------------------------------
action      |1          | uint8_t values: 1 -> set reaction, 2 -> remove reaction
emoji       |[0, 64]    | the emoji as a UTF8 byte string, or 0 length on remove
 64 = TOX_MESSAGEV2_MAX_REACTION_LENGTH
```

- every user has only 1 reaction for each message. the newest one (by alter ts and alter ts ms) is used.
- a reaction is only sent to a friend that has the capability TOX_CAPABILITY_MSGV2_REACTION.
  older clients use every alter type that is not 0 as a changed text.
- a message with an unknown alter type must be ignored.

new filetransfer type:
----------------------

TOX_FILE_KIND_MESSAGEV2_SYNC
sync a message from 1 client to another

filename shall be 'messagev2.txt'

## raw data:

```
what           |Length     | Contents
----------------------------------------------------------------
msg id         |32         | *uint8_t hash (what hash function?) to uniquely identify the message
create ts      |4          | uint32_t unixtimestamp in UTC of local clock (NTP time if poosible -> client?)
               |           | when the user typed the message
create ts ms   |2          | uint16_t unixtimestamp ms part
orig sender    |32         | pubkey of the original sender
msgV2 type     |4          | what msgV2 type is this sync message
msgv2 data     |[0, 4167]  | msgV2 raw data including header as raw bytes
```

#### 4167 = TOX_MESSAGEV2_MAX_NON_SYNC_HEADER_SIZE + TOX_MESSAGEV2_MAX_TEXT_LENGTH
#### 4241 = TOX_MAX_FILETRANSFER_SIZE_MSGV2

###### HINT:
for group and conference messages, `orig sender` is the conference id / group id.<br>
the sender peerpubkey is preprended to the actual text message.<br>
for group messages also add the message id as hexstring.<br>
in conference messages the message id is already prependend as hexstring.<br><br>
`<sender peerpubkey as uppercase hex>` `<groupmessage id as lowercase hex>` `:` `<the actual message text>`




add helper functions for sending:
---------------------------------

```
uint32_t tox_messagev2_size(uint32_t text_length, uint32_t type)
  will return the length of the raw message data to send (for each type)
  type is of TOX_FILE_KIND_MESSAGEV2_SEND
             TOX_FILE_KIND_MESSAGEV2_ANSWER
             TOX_FILE_KIND_MESSAGEV2_ALTER
             TOX_FILE_KIND_MESSAGEV2_SYNC

bool tox_messagev2_wrap(uint32_t text_length, uint32_t type, *uint8_t message_text, uint32_t ts_sec, uint16_t ts_ms, *uint8_t raw_message)
  if ts_sec and ts_ms are both "0" timestamp will be filled in my toxcore
  type is of TOX_FILE_KIND_MESSAGEV2_SEND
             TOX_FILE_KIND_MESSAGEV2_ANSWER
             TOX_FILE_KIND_MESSAGEV2_ALTER
  will fill raw_message with the raw message data to send as filetransfer
  raw_message must already be allocated to size of tox_messagev2_size() call
  text_length can be "0" (for DELETE or ACK)
  message_text can be "0" (for DELETE or ACK)
```

add helper functions for receiving:
-----------------------------------

```
bool tox_messagev2_get_message_id(*uint8_t raw_message, *uint8_t msg_id)
  will return the msg id
  msg_id has to be allocated to TOX_MESSAGEV2_MSGID_SIZE

uint32_t tox_messagev2_get_ts_sec(*uint8_t raw_message)
  will return the timestamp (seconds part)

uint16_t tox_messagev2_get_ts_ms(*uint8_t raw_message)
  will return the timestamp (milliseconds part)

bool tox_messagev2_get_message_text(*uint8_t raw_message, uint8_t *is_alter_msg, uint8_t *alter_type, *uint8_t message_text)
  will fill message_text with the message text to display
  message_text must already be allocated to TOX_MESSAGEV2_MAX_TEXT_LENGTH
  will set is_alter_msg: 0 -> not an "alter" message 1 -> is alter message
  will set alter_type: 0 -> delete message, 1 -> change text (if is_alter_msg == 0 then alter_type will be undefined)
```


### pros:
* does not break API or clients
* solves "message received out of sequence"
* adds multipart messages
* filetransfer are already fully implemented (no need to reinvent the wheel)
* prevent double message sending

### cons:
* no way to know if other node has Tox MessageV2 capability
* clients need to make changes to adopt


