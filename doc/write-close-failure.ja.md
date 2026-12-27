# 書き込みファイルのクローズ失敗時の動作・ログ・管理者の対応

書き込んだファイルのクローズが途中で失敗しても、前の内容か書き込んだ内容のどちらかが必ず残ります。多くの場合は gfmd が自動で解決し、管理者の対応は不要です。手動の復旧が必要になるのは、解決前に gfmd の再起動やフェイルオーバーが重なった場合です。

この文書は、そのときに gfmd と gfsd で何が起きているか、どのようなログが出るか、管理者が何をすればよいかをまとめたものです。

## 概要

Gfarm はファイルを書き換えてクローズすると世代番号を 1 つ進めます。以下、更新前を世代 N、更新後を世代 N+1 と書きます。

1. クライアントがクローズすると、gfmd は世代を N+1 に進め、gfsd に複製のファイル名を N から N+1 に変えるよう指示します。
2. gfsd が名前を変えて完了を報告すると、gfmd は他ホストにある世代 N の複製を削除し、N+1 の複製を作り直します。

1 と 2 の間で gfsd の停止、接続断、名前変更の失敗が起きると、gfmd には「書き込みホストの複製が N+1 として存在するか」が分かりません。gfmd は次のように動きます。

- **保留**: 世代は N+1 のまま、他ホストの世代 N の複製を削除せず保留します。保留中の複製は読めず、複製作成の対象にもなりません。
- **問い合わせ**: 書き込み中のプロセスがなく、書き込みホストの gfsd が接続していれば、gfmd が gfsd に「世代 N+1 の複製があるか」を問い合わせます。
- **N+1 がある場合**: サイズと時刻を複製に合わせ、保留していた世代 N の複製を削除します。ファイルは書き込んだ内容になります。
- **N+1 がない場合**: 世代を N に戻し、保留していた複製を有効に戻します。ファイルは前の内容のままです。書き込み途中の内容は書き込みホストに残り、その gfsd を再起動すると `/lost+found` に移ります。

保留から解決までの間、ファイルは一時的に読めません（`no such object` や `resource temporarily unavailable`）。gfsd が動いていれば通常は数秒以内に解決します。gfsd が停止している場合は、gfsd が起動して gfmd に接続するまで続きます。

## ケース別: 起きていることとログ

ログ中の `I` は inode 番号、`G` は世代番号、`HOST` は書き込みホスト、`X` は `/lost+found` のファイル名（inode 番号と世代番号の 16 進 32 桁）です。`[...]` はメッセージ番号です。先頭の関数名は経路によって変わります（`peer_unset_pending_new_generation_by_fd`、`GFM_PROTO_GENERATION_UPDATED_V2_8`、`inode_new_generation_by_cookie_finish` など）。

### 1. 保留して、書き込んだ内容が反映される

gfsd が名前を変えたあとで停止した、または完了の報告だけが届かなかった場合です。対応は不要です。

```
gfmd <notice> [1005917] ...: inode I:G: the replica on HOST may not exist, the replicas of the previous generation are kept, the gfsd will be asked what it has
gfmd <notice> [1005931] ...: gfsd connection to HOST is lost (connection aborted) during GFM_PROTO_CLOSE_WRITE: inode I:G: whether what was written is in the file is not known until the gfsd is asked (size:S)
gfmd <notice> [1005918] inode_generation_fhstat_result: inode I:G: the gfsd on HOST reported that the replica exists, the file has what was written (size:S)
```

1 行目が保留の開始、3 行目が解決です。2 行目は保留の原因（gfsd との接続断）を示し、この時点では結果が未確定です。再接続後のクローズ（`GFM_PROTO_FHCLOSE_WRITE`）で起きた場合は、2 行目が `[1005930] gfsd connection is lost during GFM_PROTO_FHCLOSE_WRITE: inode I:G: whether what was written is in the file is not known until the gfsd is asked (new size:S, old size:S)` になります。

保留しなかった場合（「制限事項と注意点」を参照）は、2 行目の代わりに `<warning>` で `inode I:G may be lost.` が出ます（`[1005932]`、再接続後のクローズでは `[1004010]`）。gfsd に問い合わせないので、結果を知らせるログは続きません。

### 2. 保留して、前の内容に戻る

gfsd が名前を変える前に停止した場合です。ファイルは前の内容のままで、書き込んだ内容は反映されていません。クライアントのクローズはエラーになっています。

```
gfmd <notice> [1005917] ...: inode I:G: the replica on HOST may not exist, the replicas of the previous generation are kept, the gfsd will be asked what it has
gfmd <notice> [1005931] ...: gfsd connection to HOST is lost (connection aborted) during GFM_PROTO_CLOSE_WRITE: inode I:G: whether what was written is in the file is not known until the gfsd is asked (size:S)
gfmd <warning> [1005919] inode_generation_fhstat_result: inode I: the gfsd on HOST reported that the replica of generation G does not exist, reverted to G-1: the file keeps the previous content, what was written is kept on the host until the gfsd is restarted
```

書き込み途中の内容は書き込みホストのスプールに残っています。そのホストの gfsd を再起動すると、起動時のスプールチェックが `/lost+found` に移します。

```
gfsd <notice> [1003528] (I:G): size mismatch, moved to /lost+found/X-HOST
gfsd <warning> [1003529] unknown file is found: registered to /lost+found/X-HOST
gfmd <notice> [1003558] I:G on HOST: invalid file replica, rejected
gfmd <notice> [1003497] inode I:G on HOST -> I2:G2: moved to lost+found
```

gfsd 側は `[1003528]` か `[1003529]` のどちらかが出ます。

### 3. gfsd は動いているが、名前の変更に失敗した

スプール上のファイルが消えていた、ディスク障害などの場合です。gfsd が書き込んだ内容をその場で `/lost+found` に登録し、クライアントのクローズはエラーになります。ファイルは前の内容に戻ります。

```
gfmd <warning> [1003484] GFM_PROTO_GENERATION_UPDATED_V2_8: inode I:G on host HOST, fd N: new generation rename: no such file or directory
gfsd <warning> [1005940] file which failed in the generation update is moved to /lost+found/X-HOST
gfmd <warning> [1005919] inode_generation_fhstat_result: inode I: the gfsd on HOST reported that the replica of generation G does not exist, reverted to G-1: the file keeps the previous content
```

### 4. 複製が 1 つしかないファイル

保留する複製がないので、gfmd は gfsd が持っているものに合わせます。

```
gfmd <notice> [1005917] ...: inode I:G: the replica on HOST is the only one, the gfsd will be asked what it has
```

このあと、次のどれかになります。

| 結果のログ（gfmd） | 状態 |
| --- | --- |
| `<notice> ... reported that the replica exists, the file has what was written (size:S)` | 書き込んだ内容。対応不要 |
| `<notice> ... reported that the replica was not renamed to generation G, reverted to G-1: the file has what was written (size:S)` | 名前は変わっていなかったが内容は書き込んだもの。世代だけ戻る。対応不要 |
| `<err> ... reported that the replica does not exist, the file has no replica` | 複製なし。続いて `[1003624] replica_check: I:G:USER: lost all replicas` が繰り返し出る。`/lost+found` からの復旧が必要 |

### 5. gfsd がクローズせずに終了した

書き込み中の gfsd プロセスが異常終了した、またはホストごと落ちた場合です。プロセスが動いていても、gfmd との接続だけが切れた場合も同じに扱われます（ログが「exited」でなく「was disconnected」なのはそのためです）。世代は進んでいませんが、複製が途中まで書き換えられている可能性があります。

他に有効な複製がある場合は、書き込みホストの複製を無効にし、他の複製の内容を保ちます。

```
gfmd <warning> [1005933] gfsd on USER@HOST was disconnected without closing write-opened file (pid:P fd:F). inode I:G: the replica on the host may be modified and is abandoned, the file keeps the content of the other replicas. the replica is kept on the host until the gfsd is restarted, and then moved to /lost+found/X-HOST (or removed, if the spool check is disabled)
```

gfmd が読み出し専用モードの間は、メタデータを更新できないので、その場では無効にできません。gfmd はその複製をメモリ上でだけ読み出しの対象から外し、読み出し専用モードの解除時に無効にします。その間も、ファイルは他の複製の内容（前の内容）で読めます。

```
gfmd <notice> gfsd on USER@HOST was disconnected without closing write-opened file (pid:P fd:F). inode I:G: the replica on the host may be modified, it is not read in read_only mode, and is abandoned when read_only mode is disabled
gfmd <warning> inode_replica_abandon_pending_read_only_disabled: inode I:G: the replica on HOST which may be modified is abandoned, the file keeps the content of the other replicas. the replica is kept on the host until the gfsd is restarted, and then moved to /lost+found/X-HOST (or removed, if the spool check is disabled)
```

接続が切れただけで gfsd プロセスが生きていた場合は、再接続後にクローズが届き、無効にした複製が有効に戻ります。

```
gfmd <notice> [1005912] ...: inode I:G: the gfsd on HOST is closing the file, the replica which was abandoned is valid again
```

複製が 1 つしかない場合や、同じ複製を別のプロセスが書き込み中の場合は無効にできません。複製が 1 つの場合は、gfmd が gfsd にサイズを問い合わせて合わせます（続きはケース 4 と同じログ）。

```
gfmd <notice> [1005934] gfsd on USER@HOST was disconnected without closing write-opened file (pid:P fd:F). inode I:G might be modified, the gfsd will be asked about the replica
```

問い合わせない場合は、次のメッセージが出ます。

```
gfmd <warning> [1004354] gfsd on USER@HOST was disconnected without closing write-opened file (pid:P fd:F). inode I:G might be modified, run gfspooldigest
```

### 6. 保留中に出るログ

保留中にスプールチェックや読み出しが、世代や大きさの合わない複製を見つけても、gfmd は削除や登録をせずそのままにします。どれも対応不要です。

```
gfmd <notice> [1005906] GFM_PROTO_REPLICA_LOST: I:G on HOST: the gfsd will be asked about this replica, ignored
gfmd <notice> [1005907] I:G on HOST: the gfsd will be asked about this replica, leave it as it is
gfmd <notice> [1005908] I:G on HOST: abandoned replica, let the gfsd move it to /lost+found
gfmd <notice> [1002244] inode(I) updated during replication: ..., the replica which may be read was abandoned or modified
```

最後の行は、失敗の時点で進行中だった複製作成の結果を捨てたことを示します。書き込み途中の内容を読んだ可能性があるため（または、gfsd への問い合わせで内容を書き込んだものに確定したため）で、複製はあとで作り直されます。

### 保留が長く続いている場合の警告

保留（または複製が 1 つのファイルの問い合わせ待ち）が 10 分以上解決しないと、gfmd は警告を出します。確認はハートビート間隔（`metadb_heartbeat_interval`、既定 180 秒）ごとなので、最初の警告は 10 分から最大でその間隔だけ遅れます。以後、間隔を延ばしながら（最長 1 日）解決するまで繰り返します。gfmd はこの間、定期的に gfsd への問い合わせをやり直します。

```
gfmd <warning> [1005914] inode I:G: the replica on HOST has not been confirmed for T seconds, the file cannot be read: the gfsd is not connected
gfmd <warning> [1005914] inode I:G: the replica on HOST has not been confirmed for T seconds, the file cannot be read: the file is opened for writing, or the removal of a replica of the previous generation is pending on another host
```

1 つ目は書き込みホストの gfsd が接続していない場合で、gfsd を起動すれば解決します。2 つ目は gfsd は接続しているが解決できない場合です。そのファイルを書き込みで開いたままのクライアントがいるか、前の世代の複製の削除が停止中の別ホストで残っています。

### 書き込み中の複製からの複製作成

複製作成の複製元の gfsd は、送った内容がメタデータのチェックサムや大きさと合わないと、その複製を壊れたものとして `/lost+found` に移します。ただし、その複製を書き込み中の gfsd プロセスがある場合（gfmd がその書き込みを知らない場合を含む）や、複製作成の途中で gfmd が内容を書き込んだものに確定した場合（ケース 4、5）は、壊れていないので移しません。その複製作成は失敗し、あとで作り直されます。どれも対応不要です。

```
gfsd <notice> [1005946] I:G: the replica is different from the checksum, but it is being written, not regarded as corrupted
gfmd <notice> [1005943] GFM_PROTO_REPLICA_LOST: I:G on HOST: the file was modified during the replication, not regarded as corrupted
gfsd <notice> [1005945] I:G: the replica is different from the metadata, but the file is being written or was modified, not regarded as corrupted
```

### 7. 保留中に書き込みホストを削除した

保留中に `gfhost -d` で書き込みホストを削除すると、gfsd に問い合わせられなくなるので、前の内容に戻します。

```
gfmd <notice> [1005915] inode_generation_uncertain_host_removed: inode I: HOST was removed before the gfsd reported whether the replica of generation G exists, reverted to G-1: the file keeps the previous content
```

### 8. 解決前に gfmd の再起動・フェイルオーバーが重なった

保留の状態は gfmd のメモリにだけあります。gfsd に問い合わせる前に gfmd が再起動またはフェイルオーバーすると、gfmd は保留を忘れ、ファイルは「世代 N+1、複製は書き込みホストと他ホストに有効」という誤った状態に見えます。複製の実体は削除されませんが、読み出しやスプールチェックのたびに「不整合な複製」として外されていきます。

**この間、誤った内容が読めることがあります。** 名前の変更が済んでいた場合、書き込みホストには世代 N+1 の実体（書き込んだ内容）がありますが、メタデータのサイズは前の内容のままです。gfsd はサイズの違いを読み出しでは検出しないので、書き込みホストからの読み出しはエラーにならず、書き込んだ内容のうち前のサイズまでの部分を返します。書き込んだ内容が前より長い場合は、その先頭部分だけです。前より短い場合は、書き込んだ内容の全体で、`gfstat` が表示するサイズ（前のサイズ）より短くなります。このときは最後まで読めるので、書き込んだ内容のチェックサムがメタデータに設定されます。この複製が外されるのは、書き込みホストの gfsd を再起動したとき（スプールチェック）です。他のホストの複製は世代 N の実体しかないので、読み出しは `file migrated` で失敗し、その時点で外されます。読み出し専用モードの間に失敗した場合も、通常のモードで保留中だった場合も同じです。

```
gfsd <notice> [1003534] physical file does not exist, delete the metadata entry for I:G
gfmd <warning> [1003485] inode I:G on HOST: invalid metadata deleted
gfsd <warning> [1003529] unknown file is found: registered to /lost+found/X-HOST
gfmd <notice> [1003497] inode I:G on HOST -> I2:G2: moved to lost+found
gfsd <notice> [1003528] (I:G): size mismatch, moved to /lost+found/X-HOST
gfmd <warning> [1003557] I:G on HOST: invalid file replica
gfmd <err> [1003624] replica_check: I:G:USER: lost all replicas
```

最終的にファイルは複製なしになり、前の内容と書き込んだ内容はどちらも `/lost+found` に入ります。手動での復旧が必要です。どのファイルが保留中だったかは gfmd のログから調べられます（「gfmd の再起動・フェイルオーバー時に保留中だったファイルを調べる」を参照）。名前の変更が済んでいて、書き込み前後でサイズが同じ場合だけは、不整合と判定されないので何も起きません。

読み出し専用モードの間に失敗した場合は、まれにチェックサムにも注意が必要です。gfmd は書き込んだファイルのクローズの時点でチェックサムを削除するので、通常は残りません。ただし、クローズから失敗までの間に、進行中だった複製作成などが前の内容のチェックサムを設定し直すことがあります。gfmd は失敗の時点でこれを捨てますが、読み出し専用モードの間はメモリからしか捨てられず、メタデータからの削除は解除時に行います。解除前に gfmd が再起動またはフェイルオーバーすると、前の内容のチェックサムがメタデータに残ります。この場合は、サイズが同じでも、書き込んだ内容の複製は読み出しや複製作成でチェックサムの不一致になります。複製が 1 つのファイルでも同じです。対象のファイルは、停止した gfmd のログに次の行が出ていて、その後に読み出し専用モードの解除の行がないものです。

```
gfmd <notice> inode_new_generation_by_fd_finish: inode I:G: the checksum is removed only from memory in read_only mode, it remains in the metadata if gfmd is restarted before read_only mode is disabled
gfmd <info> [1005130] config changed by (USER@HOST): read_only disabled
```

### スプールに残ったファイルと同じ名前が、gfsd の再起動より前に使われた

gfmd が知らないファイルがスプールに残ることがあります。たとえば、旧マスターが成功を返したメタデータの更新が、フェイルオーバーで新しいマスターに届いていなかった場合（同期スレーブの時間切れ、非同期スレーブの昇格）です。新しいマスターは、失われた更新で使われた inode 番号と世代を、別のファイルや次の更新にもう一度割り当てます。そのため、gfsd を再起動する（スプールチェックが `/lost+found` に移す）より前に、残ったファイルと同じスプール上の名前が使われることがあります。

Gfarm 2.8.13 以前の gfsd では、新しいファイルが残ったファイルの内容を引き継ぐ、または残ったファイルが黙って上書きされることがありました。Gfarm 2.8.14 以降の gfsd は、スプール上の名前を使う前に、そこにある gfmd が知らないファイルを退避します。空のファイルは退避せず、削除するか置き換えます。

| 場面 | gfsd の動作 |
| --- | --- |
| ファイルの新規作成 | その場で `/lost+found` に登録する。登録できない場合は、スプールの最上位ディレクトリに移す。どちらもできない場合は、そのオープンが `already exists` で失敗する。このとき、作成に失敗したファイルが削除されると（`gfreg` などは自動で削除する）、gfmd の指示でその名前のファイルも削除され、内容は失われる（複製の受け取りで移せない場合と同じ） |
| 書き込んだファイルのクローズ（新しい世代への名前の変更先） | スプールの最上位ディレクトリに移し、クローズのあとで `/lost+found` に登録する（同じスプールの中での名前の変更なので、大きなファイルでも複製しない）。移せない場合も、開いておいたファイルからクローズのあとで `/lost+found` に複製する。再接続のあとでもクローズを gfmd に伝えられなかった場合は登録せず、スプールの最上位ディレクトリに残す（移せなかったファイルの内容は失われる） |
| `/lost+found` に移すファイルの移動先（スプールチェックと、上の場面での `/lost+found` への登録） | スプールの最上位ディレクトリに移し、移動のあとで `/lost+found` に登録する。移せない場合は、移動をやめる（どちらのファイルも残る。ただし、クローズで移せずに名前の変更で置き換わったファイルを、開いておいたファイルから複製しようとしていた場合は、その内容は失われる） |
| 複製の受け取り | サイズが同じで、gfmd から渡されたチェックサムと一致すれば、受け取らずに、そのファイルを複製として使う（内容が同じなので、転送も、大きなファイルを二重に持つことも不要）。ただし、書き込み中のプロセスが残っているファイルは使わない。複製するファイルが書き込み中で、gfmd のチェックサムが古いかもしれない場合は、チェックサムを使わない（受け取ったあとで比べる）。チェックサムが違えば、スプールの最上位ディレクトリに移して残す。それ以外（サイズが違う、チェックサムがない）は、スプールの最上位ディレクトリに移し、複製を受け取ったあとで比べる。受け取った複製と同じ内容か、その先頭部分と同じ内容なら削除する。違う場合、比べられない場合、複製が失敗した場合は残し、次回の起動時のスプールチェックが `/lost+found` に登録する |

```
gfsd <warning> open: I:G: a file which gfmd does not know was in the spool (S bytes), moved to /lost+found/X-HOST
gfsd <warning> GFS_PROTO_CLOSE: I:G: a file which gfmd does not know was in the spool (S bytes), moved to /lost+found/X-HOST
gfsd <warning> GFS_PROTO_REPLICA_ADD_FROM: I:G: a file which gfmd does not know was in the spool (it differs from the replica which is received now), moved to PATH, it will be registered to /lost+found at the next spool_check
gfsd <info> GFS_PROTO_REPLICA_ADD_FROM: I:G: a file which gfmd does not know was in the spool, it has the same size and the same checksum as the file which is replicated now, used as the replica without receiving it
gfsd <info> GFS_PROTO_REPLICA_ADD_FROM: I:G: a file which gfmd does not know was in the spool, it has the same content as the replica which is received now, removed
gfsd <info> GFS_PROTO_REPLICA_ADD_FROM: I:G: a file which gfmd does not know was in the spool, it has the same content as the first S bytes of the replica which is received now, removed
```

`I:G` は、その名前を使おうとした（新しい）ファイルの inode 番号と世代です。退避されたファイルは、同じ番号を持っていた別のファイル、または同じファイルの失われた更新の内容です。行頭の `open` などは、見つけた処理の名前です。`PATH` はスプールの最上位ディレクトリのファイルで、スプール内のパス名の `/` を `_` に変えた名前（`data_00000000_00_00_00_...`）です。その名前のファイルがすでにあるときは、上書きしないように `-1` から `-99` までの番号が後ろに付きます。すべて使われている場合は移せず、エラーになります。

最後の 3 つの info は、複製の途中や直後に gfmd がフェイルオーバーした場合に出ます。新しいマスターはその複製作成を知らないので、受け取りを終えた複製（gfmd のログは `orphan replication`）や、途中まで受け取った複製が、登録されずに残ります。複製は先頭から順に書くので、途中までの複製は、複製の先頭部分と同じ内容です。受け取りを終えた複製は、gfsd を再起動すれば、起動時のスプールチェックが複製として登録します。gfsd を再起動する前に、同じファイルの複製が同じホストにもう一度作られると、チェックサムが一致したファイルはそのまま複製として使われます。それ以外で、残っていたファイルが、受け取った複製と同じか、その先頭部分と同じ場合は、削除されます。どちらも対応は不要です。

スプールディレクトリが複数ある場合、ほかのスプールディレクトリにある同じ inode 番号と世代のファイルも、そのスプールの最上位ディレクトリに移します（gfsd は先頭のスプールから順に探すので、残すと正しい複製の代わりに使われるため）。

その場で登録できない場合は、スプールの最上位ディレクトリに残り、次回の起動時のスプールチェックがもう一度登録します。

ただし、`/lost+found` に同じ名前（`X-HOST`）のエントリがすでにある場合は、gfmd が登録を断ります（gfmd のログは `[1003477] ... cannot create /lost+found/X-HOST: already exists`）。使い直すのは、複製がなく、大きさと更新時刻が登録するファイルと同じエントリ（登録の途中で失敗したもの）だけです。何度起動しても登録できず、ファイルは最上位ディレクトリに残り、起動のたびにエラーが出ます。2 回のフェイルオーバーで、同じ inode 番号と世代のファイルが同じホストで 2 回失われた場合や、同じ名前に番号の付いたファイル（`-1` など）がある場合に起こります。管理者が `/lost+found` のエントリの名前を変えてから gfsd を再起動すると、登録されます。登録の途中で失敗した場合は、次の登録までの間、`/lost+found` に複製のない（読めない）エントリが見えることがあります。

`/lost+found` のエントリへの名前の変更のあとで、複製の登録だけが失敗した場合（読み出し専用モードへの切り替えが間に入った場合など）は、ファイルはそのエントリの実体の位置にあり、次回の起動時のスプールチェックが複製として登録します。

```
gfsd <warning> open: I:G: a file which gfmd does not know was in the spool, it was moved to /lost+found, but its replica cannot be registered now (ERROR), it will be registered at the next spool_check
```

```
gfsd <warning> GFS_PROTO_CLOSE: I:G: a file which gfmd does not know was in the spool, it cannot be registered to /lost+found now (ERROR), moved to PATH, it will be registered at the next spool_check
```

warning が出たファイルは、利用者の書き込んだ内容である可能性があります。`/lost+found` のファイルの内容を確認し、必要なら利用者に渡すか、書き戻します（「複製なしになったファイルを復旧する」の手順 4）。フェイルオーバーで失われた更新そのものは、この動作では戻りません。

### 9. 読み出し専用モードの間に、書き込んだファイルをクローズした（クローズの遅延）

書き込んだ内容が失われるわけではありませんが、クライアントにはエラーを返すので、関連する動作としてまとめます。gfmd は読み出し専用モードの間、書き込んだファイルのクローズを断ります（メタデータを更新できないため）。gfsd は、読み出し専用モードが解除されるまでクローズをやり直します。間隔は最初が 1 秒で、`spool_server_read_only_retry_interval`（デフォルト 10 秒）まで倍にしていきます。

gfsd はクローズを断られた時点でクライアントに「遅延」を返し、解除までクローズをやり直して、解除後に完了させます。Gfarm 2.8.14 以降のクライアントのクローズは、すぐに `close delayed until read-only mode is disabled` で失敗します（errno は `EINPROGRESS`）。書き込んだ内容は、通常、解除後に反映されますが、保証はされません（下記）。そのため、成功ではなくエラーとして返し、ユーザーが解除後にファイルを確認するか、もう一度書き込めるようにしています。

```
gfsd <info> GFS_PROTO_CLOSE_WRITE: inode I:G: the close is delayed until read_only disabled
gfsd <info> inode I:G: the delayed close is completed
```

クライアントが接続したままの間、gfsd はクライアントの要求を処理しながら、ログを出さずにやり直します。クライアントが終了すると、gfsd はその後のやり直しを `[1005225] close_write: inode I:G waiting for S seconds until read_only disabled` として出します。どちらの場合も、完了すると最後の行が出ます。

それより前のクライアントは「遅延」を知らないので、クローズはすぐに `unknown error` で失敗します（`gfarm_error_string: unknown error: 109` も出ます）。書き込んだ内容は、新しいクライアントの場合と同じように、通常は解除後に反映されます。2.8.13 以前の gfsd は、クローズが完了するまでクライアントに応答しません。読み出し専用モードが `network_receive_timeout`（デフォルト 60 秒）より長く続くと、クライアントのクローズは `operation timed out` で失敗しますが、この場合も書き込んだ内容は解除後に反映されます。

コマンドなどは次のようになります。

- **gfreg** は `closing URL: close delayed until read-only mode is disabled. check the file or run again after read-only mode is disabled` を出し、終了コード 1 で終わります。
- **gfpcopy、gfcp、gfpconcat** は一時ファイル（gfpcopy は `コピー先__tmp_gfpcopy__`、gfcp と gfpconcat は `コピー先_tmp_gfcp_` または `コピー先_tmp_gfpconcat_`）に書き込んでから名前を変えるので、コピー先は更新されません。読み出し専用モードでは一時ファイルの名前の変更も削除もできないので、一時ファイルは残り、書き込んだ内容は解除後に一時ファイルに反映されます。gfpcopy はそのファイルのコピーを再試行せずに失敗として数えます。解除後に一時ファイルを消してから、もう一度実行してください。gfpcopy の `-e` オプションは、一時ファイルがあると別の gfpcopy がコピー中とみなしてそのファイルを飛ばすので、消さずに再実行するとコピーされません。gfcp と gfpconcat は終了コード 2 で終わります。これらは再実行時に一時ファイルを消して作り直します。
- **gfarm2fs** は、クローズ（`gfs_pio_close()`）を FUSE の release で行うので、エラーを `close(2)` に返せません。`close(2)` は成功し、エラーは gfarm2fs のログに出るだけです。gfarm2fs 経由で書き込んだ場合は、解除後にファイルを確認してください。

解除まで、または解除直後は次のようになります。

- **メタデータ（サイズ、世代）は前の値のままです。** 書き込みホスト以外の複製からは前の内容が読めます。書き込みホストの複製は書き換えられているので、そこからは書き込んだ内容が、前のサイズまで、または全体が読めることがあります（ケース 8 と同じ理由）。
- **読み出し専用モードの間は、同じファイルを書き込みで開き直すことはできません。** 書き込みでのオープンが `read only file system` で断られます。ただし、解除から gfsd がクローズをやり直すまで（最大で `spool_server_read_only_retry_interval`）の間は開けます。このときは、別のクライアントが書き込み中のファイルを開いた場合と同じです。書き込みホストで開いた場合は、後の書き込みが成功し、ファイルはその内容になります。別のホストで書き込もうとした場合は `file migrated` で失敗し、ファイルは遅延していたクローズで確定した内容になります。
- **解除から確定まで、最大で `spool_server_read_only_retry_interval` かかります。** gfsd が次にやり直す時点で確定します。
- **チェックサムは、通常、gfsd が計算したものがクローズの完了時に設定されます。** ただし、ローカルアクセス（`direct_local_access` が有効、既定）では、書き込みが gfsd を経由しないので、gfsd は計算せず、設定されません。`client_digest_check` を有効にしている場合はクライアントが計算しますが、クローズの時点では gfmd が断るので送りません。どちらの場合も、チェックサムはその後の読み出しや複製作成のときに設定されます。
- **読み出し専用モードになる前に gfsd に送っていない内容は、クローズの遅延になりません。** libgfarm は書き込みをバッファにためてから gfsd に送り、gfsd 上のファイルは最初に送るときに開きます。読み出し専用モードの間はこのオープンが断られるので、書き込み（クローズ時のバッファのフラッシュを含む）が `read only file system` で失敗します（以前からの動作です）。
- **読み出しで開いたファイルのクローズは遅延しません。** チェックサムのないファイルを最後まで読み出すと、gfsd は計算したチェックサムをクローズの時点で設定しますが、読み出し専用モードでは gfmd が断るので、設定せずにクローズします。gfsd のログに `inode I:G: the checksum calculated by a read is not set in read_only mode`（info）が出ます。チェックサムはその後の読み出しのときに設定されます。以前は、このクローズも解除まで待っていました。

gfmd がフェイルオーバーした場合、`gfstatus -Mm` で設定した読み出し専用モードは新しいマスターに引き継がれません。新しいマスターの `gfmd.failover.conf` に `read_only enable` がなければ、gfsd はフェイルオーバーの後にクローズを完了します。`read_only enable` がある場合（`doc/disaster.ja` の方針 (a)）は、新しいマスターも昇格後に読み出し専用モードになるので、クローズは遅延したままです。gfsd は新しいマスターに対してクローズをやり直し、解除後に完了します。

次の場合は、クローズが完了しません。

- **gfsd を停止・再起動した場合。** gfsd は、書き込みで開いたファイルがある間は終了を待ちます（以前からの動作です）。遅延中のクローズも同じで、`systemctl stop gfsd` は解除まで、または systemd の `TimeoutSec`（300 秒）まで待ちます。その時点で強制終了されると、クローズは完了しません。結果はケース 5 と同じです。複製が 2 つ以上あれば前の内容に戻り、書き込んだ内容は gfsd の再起動時に `/lost+found` に移ります。複製が 1 つならば、解除後に書き込んだ内容で確定します。

### 10. 書き込み中に gfmd が再起動・フェイルオーバーした

2.8.13 以前は、この場面で書き込んだ内容が `/lost+found` に移りました。書き込んだ内容の扱いに関わる動作として、ここにまとめます。

どのホストがファイルを書き込み中かは、以前は gfmd のメモリにだけありました。新しいマスターは書き込み中と知らないので、同じファイルの別の書き込みを他のホストに割り当てたり、書き込み中の複製を複製作成の元にしたり削除したりしました。その結果、先の書き込みのクローズが `conflict detected` や `[1004023]` で失敗し、内容が `/lost+found` に移ることがありました。

Gfarm 2.8.14 以降の gfmd は、gfsd が書き込みで開いたとき、書き込みホストと数をメタデータ（利用者には見えない拡張属性 `gfarm.writing_host`）に記録します。マスターになった gfmd（昇格、起動のどちらも）は記録から書き込み中の状態を引き継ぎ、次のログを出します。

```
gfmd <notice> the writers of N file(s) are recovered
```

引き継いだ書き込みは、通常の書き込みと同じに扱われます。

- 同じファイルの別の書き込みは、同じホストに割り当てられます。別のホストを指定した書き込みは `file migrated` で失敗します。
- 書き込みが終わるまで、複製の作成と削除は行われません。
- 書き込みホストの gfsd がクローズすると解除され、通常どおり世代が更新されます。

Gfarm 2.8.14 以降の gfsd は、新しいマスターに接続し直したとき、書き込みで開いているファイルを知らせます。

```
gfsd <info> DIAG: inode I:G: claimed as write-opened
```

gfmd は、フェイルオーバーの通知を送る時点（マスターになってから `failover_notify_delay` 秒後）でバックチャネルがすでに接続しているホストには、通知を送りません。そのホストの gfsd のプロセスは、通知を受けないので、gfmd に要求を送るまで接続し直しません。そこで gfsd は、バックチャネルが gfmd に接続するたびに、書き込みで開いているファイルがあって、gfmd との接続が切れているプロセスだけを接続し直させ、知らせさせます（DIAG は `claim signal`）。接続し直すと、そのプロセスのクライアントはフェイルオーバーからの回復の処理を行うので、それが必要なプロセスに限っています。

```
gfsd <notice> [1003348] claim signal: gfmd may be failed over, trying to reconnect
```

知らせた gfsd のプロセスの接続が切れると、gfmd は 30 秒待ちます。フェイルオーバーの直後は、生きている gfsd のプロセスが接続し直すことがあるためです（接続エラーで接続し直したあとに、フェイルオーバーの通知でもう一度接続し直す場合）。そのプロセスがもう一度知らせてくれば、書き込みはそのまま続きます。gfsd は知らせにプロセス ID を付けるので、古い接続の後始末より先に新しい接続の知らせが届いた場合も、同じプロセスのものとして引き継がれます。知らせてこなければ、プロセスがクローズせずに終了したものとして、ケース 5 と同じ処理（放棄、または複製が 1 つなら問い合わせ）になります。期限はファイルごとに 1 つです。同じファイルを同じホストの別のプロセスも書き込んでいて、一度も知らせていないものがある場合は、30 秒ではなく、マスターになってから 600 秒の期限まで待ちます（ログの秒数は、その期限までの秒数です）。

```
gfmd <info> inode I:G: gfsd on HOST was disconnected without closing the file which it claimed, the writers of the file which are not claimed within 30 seconds will be abandoned
gfmd <notice> inode I:G: N recovered writer(s) on HOST are abandoned, since the gfsd does not claim them
```

そのときホストごと接続が切れていれば、理由は `the host is not connected` になります。

引き継いだ書き込みに対応する gfsd のプロセスが見つからない場合も、ケース 5 と同じ処理になります。理由はログの末尾に出ます。

```
gfmd <notice> inode I:G: N recovered writer(s) on HOST are abandoned, since REASON
```

書き込みホストの複製を無効にした場合は、ケース 5 と同じく warning も出ます（`the host is removed` の場合は出ません）。複製が 1 つだけの場合は、無効にせず gfsd に問い合わせます。

```
gfmd <warning> DIAG: inode I:G: the replica on HOST which may be modified is abandoned, the file keeps the content of the other replicas. the replica is kept on the host until the gfsd is restarted, and then moved to /lost+found/X-HOST (or removed, if the spool check is disabled)
```

| REASON | 場面 | 時期 |
| --- | --- | --- |
| `the host is not connected` | 期限になっても、書き込みホストが接続していない | マスターになってから 600 秒から 10 秒以内。知らせたプロセスの接続が切れた場合は、それから 30 〜 40 秒後 |
| `the host is removed` | 書き込みホストを `gfhost -d` で削除した（知らせたプロセスの分も含む） | 削除時 |
| `the gfsd does not claim them` | 書き込みホストは接続しているが、プロセスが知らせてこない（gfsd のプロセスが終了した、記録が古い、など） | `the host is not connected` と同じ |

それまでの間、そのファイルの書き込みは記録されたホストに限られます。放棄のあとに gfsd のプロセスがクローズしてきた場合、ファイルがその間に変更されていなければ、複製は有効に戻ります。

放棄のあとにファイルが別のホストで更新され、その世代がこのホストに複製されていた場合、遅れて届いたクローズを gfmd は受け付けますが、gfsd が複製の入れ替わりを検出します。書き込んだ内容は反映されず、gfsd が `/lost+found` に登録します。ファイルの内容は別のホストでの更新のまま残りますが、世代が 1 つ進み、ほかのホストの複製は作り直しになります。

```
gfmd <warning> [1003702] GFM_PROTO_GENERATION_UPDATED_BY_COOKIE_V2_8: inode I:G2 on host HOST, cookie N: new generation rename: conflict detected
gfsd <err> [1004133] inode I:G: new generation G1 -> G2: st_ino old:... differs from new:... - an update conflict, the file was updated while the connection to gfmd was lost
gfsd <warning> inode I:G: what was written is not reflected to the file, it is saved as /lost+found/X-HOST
```

別のホストでの更新がこのホストに複製されていなければ、クローズは `[1004023]` で拒否されます。

注意点:

- 既存のファイルを gfsd が書き込みで開くたびに、記録のためのメタデータの更新（同期スレーブの応答を待つトランザクション）が増えます。
  - 既存のファイルを開いて書き込み、クローズする: 1 回増えます。
  - 既存のファイルを読み書き両用で開いて読み出しだけ行い、クローズする: 記録の追加と削除で、最大 2 回増えます。以前は、アクセス時刻を記録しない限り、メタデータを更新しない操作でした。
  - 新規作成、読み出し専用のオープン、書き込みで開いて何もせずにクローズする操作（gfsd に届かない）には影響しません。
  - 試験環境（WSL2 上の docker/dist、同期スレーブ 1 台、1 クライアント、500 回の平均を 3 回）での 1 回あたりの時間は次のとおりです。ジャーナルの書き込みが遅い環境で、`gfchmod` 1 回（トランザクション 1 つ）が約 18 ミリ秒かかります。値は環境によって変わります。

    | 操作 | 記録なし（分岐元の 2.8） | 記録あり |
    |---|---|---|
    | 既存のファイルを開いて 1 バイト書き、クローズ | 17.6〜17.9 ミリ秒 | 26.0〜26.4 ミリ秒 |
    | 読み書き両用で開いて 1 バイト読み、クローズ | 0.78〜0.81 ミリ秒 | 17.3〜18.1 ミリ秒 |
    | 書き込みで開いて何もせずクローズ | 0.17〜0.18 ミリ秒 | 0.20 ミリ秒 |
    | 読み出し専用で開いて 1 バイト読み、クローズ | 0.75〜0.80 ミリ秒 | 0.71〜0.76 ミリ秒 |
    | 新規作成して 1 バイト書き、クローズ | 43.6〜44.0 ミリ秒 | 43.7〜44.3 ミリ秒 |
- Gfarm 2.8.14 以降の gfsd は、Gfarm 2.8.13 以前の gfmd に接続できません。gfmd を先に更新してください。
- Gfarm 2.8.13 以前の gfmd がマスターになった場合は、引き継ぎません（以前の動作）。記録（拡張属性 `gfarm.writing_host`）は更新も削除もされずに残ります。その間、`gfxattr -l` などの一覧に名前が出ますが、取得・設定・削除はできません（`operation not supported`）。あとで 2.8.14 以降の gfmd がマスターになると、記録の世代番号がファイルの世代番号と違うもの（その間に更新されたファイル）は古い記録として引き継がずに削除し、`the record of the writing host is stale or invalid, ignored` を出します。世代番号が同じもの（書き込み中のまま、または書き込まずにクローズした）は引き継ぎ、書き込みが残っていなければ上の表の `the gfsd does not claim them` の理由で放棄されます。
- 書き込みで開いたが書き込まなかったファイルも引き継がれます。Gfarm 2.8.14 以降の gfsd は、クローズのときに解除を知らせます。Gfarm 2.8.13 以前の gfsd は書き込みを知らせず、書き込まないクローズも知らせないので、そのホストの引き継いだ書き込みは、クローズされなければ、マスターになってから 600 秒後に解除されます。プロセスが動いているかどうかを gfmd は判断できないので、info の `... are released, since the gfsd is Gfarm 2.8.13 or older and does not claim them ...` だけを出し、複製を無効にしたことの warning は出しません。プロセスがまだ書き込んでいる場合も解除されますが、そのあとのクローズで、ファイルがその間に変更されていなければ、複製は有効に戻ります。書き込まずにクローズしていた場合は、そのホストの複製は無効のままになり（ほかに複製がある場合）、gfsd の再起動時に `/lost+found` に移ります。ファイルの内容はほかの複製にあり、複製は作り直されます。
- Gfarm 2.8.14 以降の gfsd のプロセスは、フェイルオーバーの通知、gfmd への次の要求、バックチャネルの接続のどれかで知らせます。通知が届かなくても、バックチャネルが接続すれば知らせます。クライアントの要求の合間だけでなく、1 つの要求が長く続く一括の読み書き（`gfs_pio_sendfile()`、`gfs_pio_recvfile()` による転送）の途中でも、書き込みで開いているファイルがあれば、1 秒ごとに通知を確かめて知らせます。その間、転送は gfmd への接続の分だけ止まります。ただし、知らせる途中で gfmd との接続が切れたか、gfmd が受け付けなかった（どちらも notice の `not claimed`）プロセスが、その後 gfmd に何も要求しないまま、マスターになってから 600 秒たつと、プロセスが動いていても上の表の `the gfsd does not claim them` の理由で放棄されます。そのあとのクローズで、ファイルがその間に変更されていなければ、複製は有効に戻ります。
- 旧マスターが成功を返した更新が新しいマスターに届いていない場合（同期スレーブの時間切れ、非同期スレーブの昇格）は、記録も失われ、以前と同じ動作になります。
- gfmd を通常の手順で停止すると、オープン中に削除されたファイルは停止時に削除されます（以前からの動作）。異常終了のあとに gfmd をマスターとして起動した場合も、起動時に削除されます（以前からの動作。フェイルオーバーでの昇格では削除されません）。そのファイルに書き込んでいたプロセスのクローズは失敗し、内容は `/lost+found` に移ります。

## ログメッセージ一覧

管理者の対応が必要なものは warning 以上、不要なものは notice 以下で出ます。復旧の作業が必要なのは、`lost all replicas` が出続ける場合と、`the file has no replica` が出た場合です。`has not been confirmed for T seconds` が出た場合は、保留が解決していないので原因を取り除きます。`what was written is not reflected to the file` が出た場合は、必要なら `/lost+found` から書き込んだ内容を取り出します。

### この動作に固有のメッセージ

| 出力元・レベル・番号 | メッセージ（要点） | 意味 | 対応 |
| --- | --- | --- | --- |
| gfmd notice [1005917] | `the replica on HOST may not exist, the replicas of the previous generation are kept, the gfsd will be asked what it has` | 保留を開始した。ファイルは一時的に読めない | 不要。HOST の gfsd が止まっていれば起動する |
| gfmd notice [1005931] / [1005930] | `gfsd connection (to HOST) is lost ... inode I:G: whether what was written is in the file is not known until the gfsd is asked` | 保留（または問い合わせ待ち）の原因が gfsd との接続断であることを示す。結果は続く `inode_generation_fhstat_result` の行で分かる | 不要 |
| gfmd notice [1005917] | `the replica on HOST is the only one, the gfsd will be asked what it has` | 複製が 1 つのファイルで結果が不明。gfsd に問い合わせる | 同上 |
| gfmd notice | `the gfsd on HOST reported that the replica exists (does not exist), the file cannot be read until read_only mode is disabled and the gfsd is asked again` | 読み出し専用モード中の問い合わせ結果。まだ解決していない。読み出し専用モードを解除すると、もう一度問い合わせて解決する | 不要。読み出し専用モードの解除まで、そのファイルは読めない |
| gfmd notice | `inode I:G: the checksum is removed only from memory in read_only mode, it remains in the metadata if gfmd is restarted before read_only mode is disabled` | 読み出し専用モード中の失敗で、クローズの後に設定し直された前の内容のチェックサムを、メモリからだけ捨てた（まれ）。メタデータからは読み出し専用モードの解除時に削除する | 不要。解除前に gfmd が再起動またはフェイルオーバーした場合は、ケース 8 を参照 |
| gfmd info [1005130] | `config changed by (USER@HOST): read_only enabled (disabled)` | 読み出し専用モードを有効（無効）にした | 不要 |
| gfmd info | `GFM_PROTO_REOPEN (USER@HOST): inode I:G: not settled until read_only mode is disabled` | 読み出し専用モード中に、解決していないファイルの読み出しを断った（利用者には `resource temporarily unavailable`） | 不要 |
| gfmd notice [1005918] | `the gfsd on HOST reported that the replica exists, the file has what was written (size:S)` | 解決。書き込んだ内容になった | 不要 |
| gfmd warning [1005919] | `the gfsd on HOST reported that the replica of generation G does not exist, reverted to G-1: the file keeps the previous content` | 解決。前の内容に戻った。書き込みは反映されていない | 書き込んだ内容が必要なら `/lost+found` から取り出す |
| gfmd notice [1005922] | `the gfsd on HOST reported that the replica was not renamed to generation G, reverted to G-1: the file has what was written` | 解決（複製 1 つ）。世代だけ戻り、内容は書き込んだもの | 不要 |
| gfmd err [1005923] | `the gfsd on HOST reported that the replica does not exist, the file has no replica` | 複製 1 つのファイルで、複製がどちらの世代名でも見つからない | `/lost+found` から復旧する |
| gfmd warning [1005933] | `gfsd on USER@HOST was disconnected without closing write-opened file ... the replica on the host may be modified and is abandoned, the file keeps the content of the other replicas ...` | gfsd のプロセスの接続がクローズせずに切れた（プロセスの終了、または接続断）。書き込みホストの複製を無効にした | 書き込み途中の内容が必要なら、HOST の gfsd を再起動して `/lost+found` から取り出す |
| gfmd notice | `gfsd on USER@HOST was disconnected without closing write-opened file ... it is not read in read_only mode, and is abandoned when read_only mode is disabled` | 読み出し専用モード中に gfsd のプロセスの接続がクローズせずに切れた（プロセスの終了、または接続断）。書き込みホストの複製を読み出しの対象から外した。解除時に無効にする | 不要 |
| gfmd warning | `DIAG: inode I:G: the replica on HOST which may be modified is abandoned ...` | 読み出し専用モードの解除時に、上の複製を無効にした（DIAG は `inode_replica_abandon_pending_read_only_disabled`）。または、引き継いだ書き込みを放棄して、書き込みホストの複製を無効にした（ケース 10、DIAG は `inode_recovered_writers_watcher` など。ホストの削除では出ない） | 書き込み途中の内容が必要なら、HOST の gfsd を再起動して `/lost+found` から取り出す |
| gfmd warning | `inode_replica_abandon_pending_read_only_disabled: inode I:G: the replica on HOST which may be modified cannot be abandoned, it is valid again, run gfspooldigest` | 解除時に無効にできなかった（他に有効な複製がなくなった場合など）。複製は有効に戻した | `gfspooldigest` で内容を確認する |
| gfsd info | `GFS_PROTO_CLOSE_WRITE: inode I:G: the close is delayed until read_only disabled` | 読み出し専用モードの間に書き込んだファイルをクローズした。gfsd がクライアントに遅延を返した。クライアントのクローズは `close delayed until read-only mode is disabled` で失敗し、gfsd が解除後に完了させる（ケース 9） | 不要。クライアントのユーザーは、解除後にファイルを確認する |
| gfsd info | `inode I:G: the delayed close is completed` | 遅延していたクローズが完了した | 不要 |
| gfsd info | `inode I:G: the checksum calculated by a read is not set in read_only mode` | 読み出し専用モードの間に、チェックサムのないファイルを最後まで読み出してクローズした。gfmd が断るので、計算したチェックサムは設定しない（ケース 9） | 不要。チェックサムはその後の読み出しのときに設定される |
| gfsd warning | `inode I:G: the delayed close failed: ERROR` | 遅延していたクローズが失敗した。クライアントには伝わらない | ケース 1〜4 と同じく、gfmd のログで結果を確認する |
| gfmd notice [1005912] | `the gfsd on HOST is closing the file, the replica which was abandoned is valid again` | 接続が切れただけだった。無効にした複製を戻した | 不要 |
| gfmd notice [1005915] | `HOST was removed before the gfsd reported whether the replica of generation G exists, reverted to G-1` | 保留中に書き込みホストが削除された。前の内容に戻した | 不要 |
| gfmd warning [1005914] | `inode I:G: the replica on HOST has not been confirmed for T seconds ...` | 保留や問い合わせ待ちが 10 分以上続いている。保留中のファイルは読めない | HOST の gfsd が停止していれば起動する。接続済みなら、書き込みで開いたままのクライアントや、停止中の他ホストを確認する |
| gfmd notice [1005934] | `gfsd on USER@HOST was disconnected without closing write-opened file ... might be modified, the gfsd will be asked about the replica` | gfsd のプロセスの接続がクローズせずに切れた（プロセスの終了、または接続断）。複製が 1 つなので、gfsd にサイズを問い合わせる | 不要 |
| gfmd notice [1005906] | `GFM_PROTO_REPLICA_LOST: I:G on HOST: the gfsd will be asked about this replica, ignored` | 保留中。複製が見つからないという報告を無視した | 不要 |
| gfmd notice [1005907] | `I:G on HOST: the gfsd will be asked about this replica, leave it as it is` | 保留中。スプールチェックが見つけた複製をそのままにした | 不要 |
| gfmd notice [1005908] | `I:G on HOST: abandoned replica, let the gfsd move it to /lost+found` | 無効にした複製をスプールチェックが見つけた。`/lost+found` に移させる | 不要 |
| gfsd notice [1005946] | `I:G: the replica is different from the checksum, but it is being written, not regarded as corrupted` | 複製作成の複製元で、書き込み中の複製がチェックサムと合わなかった。壊れていないので `/lost+found` に移さない | 不要 |
| gfmd notice [1005943] | `GFM_PROTO_REPLICA_LOST: I:G on HOST: the file was modified during the replication, not regarded as corrupted` | 複製作成の途中で内容を確定した複製について、壊れているという報告を断った | 不要 |
| gfsd notice [1005945] | `I:G: the replica is different from the metadata, but the file is being written or was modified, not regarded as corrupted` | gfmd が `/lost+found` への移動を断った（書き込み中、または上の場合） | 不要 |
| gfmd info [1005899] / [1005900] | `GFS_PROTO_FHSTAT(I, G, HOST): ...` | gfsd への問い合わせが失敗した。gfsd が再接続したときにやり直す | 不要 |
| gfsd warning [1005940] | `file which failed in the generation update is moved to /lost+found/X-HOST` | 名前の変更に失敗した。書き込んだ内容を `/lost+found` に登録した | 書き込んだ内容が必要ならそこから取り出す |

### 関連するメッセージ

| 出力元・番号 | メッセージ（要点） | この場面での意味 |
| --- | --- | --- |
| gfmd warning [1005932]（行末に `: エラー` が付く場合は err [1005486]） | `gfsd connection to HOST is lost (...) during GFM_PROTO_CLOSE_WRITE: inode I:G may be lost. (size:S)` | クローズの途中で gfsd との接続が切れ、保留も問い合わせもしなかった。複製の状態は不明のまま。行末に `: エラー` が付く `[1005486]` は、gfmd 内部の後始末も失敗したことを示す |
| gfmd warning [1004010] | `gfsd connection is lost during GFM_PROTO_FHCLOSE_WRITE: inode I:G may be lost.` | 同上（再接続後のクローズの場合） |
| gfmd warning [1003484] | `inode I:G on host HOST, fd N: new generation rename: ...` | gfsd が名前の変更に失敗したと報告した |
| gfmd warning [1004354] | `gfsd on USER@HOST was disconnected without closing write-opened file ... might be modified, run gfspooldigest` | gfsd のプロセスの接続がクローズせずに切れた（プロセスの終了、または接続断）が、複製を無効にできず、gfsd にも問い合わせない（別の書き込みがある、など） |
| gfmd notice | `the writers of N file(s) are recovered` | マスターになった gfmd が、書き込み中の状態を引き継いだ（ケース 10） |
| gfmd notice | `inode I:G: N recovered writer(s) on HOST are abandoned, since REASON` | 引き継いだ書き込みを、クローズされないまま放棄した（ケース 10） |
| gfmd info | `inode I:G: gfsd on HOST was disconnected without closing the file which it claimed, the writers of the file which are not claimed within T seconds will be abandoned` | 書き込みを知らせた gfsd のプロセスの接続が切れた。接続し直して知らせてくれば続く。知らせてこなければ、T 秒（通常 30 秒）から 10 秒以内に上の `are abandoned` が出る |
| gfmd info | `inode I:G: N recovered writer(s) on HOST are released, since the gfsd is Gfarm 2.8.13 or older and does not claim them. the replica on the host is not used until the gfsd closes the file` | 2.8.13 以前の gfsd のホストの引き継いだ書き込みを、期限で解除した。ほかに複製があれば、そのホストの複製は無効になり、gfsd がクローズすれば有効に戻る。対応は不要 |
| gfmd notice | `inode I:G: N recovered writer(s) on HOST are released, since the gfsd reports that it does not have the replica` | 書き込みホストの gfsd が、複製がないと知らせてきたので、知らせのない引き継いだ書き込みを解除した。gfmd がファイルを開く要求を処理したあと、応答が gfsd に届く前にフェイルオーバーした場合に起こる（gfsd はファイルを作っていない）。read_only モードの間は解除しない。続けて `replica lost, replica metadata removed` が出て、クライアントは開き直す。対応は不要 |
| gfmd notice | `inode I:G: a replica on HOST is not added, since the host is removed` | `gfhost -d` で削除したホストの gfsd のプロセスがまだ接続していて、複製を登録しようとした（クローズなど）ので断った。スレーブの gfmd は、知らないホストの複製の追加を適用できずに異常終了するため。対応は不要 |
| gfmd notice | `inode I:G on HOST: not registered to /lost+found, since the host is removed` | 同じく、削除したホストの gfsd のプロセスが、書いた内容を `/lost+found` に登録しようとしたので断った。内容はそのホストのスプールに残る。ホストを登録し直して gfsd を起動すれば、起動時の確認で `/lost+found` に登録される |
| gfmd notice | `inode I:G: the record of the writing host is stale or invalid, ignored` | 記録が古い（記録のあとにファイルが更新された、ホストや複製がない）ので引き継がなかった。記録はあとで削除される（ケース 10） |
| gfsd info | `DIAG: inode I:G: claimed as write-opened` | gfsd が、書き込みで開いているファイルを新しいマスターに知らせた（ケース 10）。DIAG は知らせたきっかけで、`failover signal`（フェイルオーバーの通知）、`claim signal`（バックチャネルの接続）、`gfmd connection` など（gfmd との接続エラー）がある |
| gfsd notice | `DIAG: inode I:G: not claimed: ERROR` | 知らせる途中で gfmd との接続が切れた（次に接続し直したときに知らせる）、または gfmd が知らせを受け付けなかった（メモリ不足など）。マスターになってから 600 秒たっても知らせがなければ、`the gfsd does not claim them` の理由で放棄される。gfmd がフェイルオーバーしていない、またはフェイルオーバーのあとに開いたファイルの場合（`no such object`）は debug で出る |
| gfmd err | `no memory to ...`（`remember the file which is being written`、`handle N files which are being written`、`recover the writers on HOST`）、`create_detached_thread(recovered_writers_watcher): ERROR` | メモリ不足などで、書き込みを引き継げない、または期限での放棄ができない。監視スレッドを起動できなかった場合（`create_detached_thread`）は、引き継いだ書き込みが期限を過ぎても放棄されない。そのファイルが次に開かれるときなどに起動をやり直すので、通常は対応不要。同じエラーが続く場合は gfmd を再起動する |
| gfsd warning | `kill(CLAIM_SIGNAL): ERROR` | バックチャネルが接続したあと、同じホストの gfsd のプロセスに知らせを促せなかった。フェイルオーバーの通知か gfmd への次の要求で知らせるので、通常は対応不要。どちらもなければ、600 秒後に `the gfsd does not claim them` の理由で放棄される |
| gfsd（接続エラーは notice、ほかは err） | `DIAG: write open release: ERROR` | 引き継がれた書き込みを、書かずにクローズしたことを gfmd に知らせられなかった。接続し直して 1 回やり直す。それでも失敗した場合は、マスターになってから 600 秒後に放棄される |
| gfsd（同上）[1003509] [1003510] | `inode I generation G: error occurred during close operation for writing after reconnecting to gfmd: ERROR` | gfmd に接続し直したあとの、書き込んだファイルのクローズが失敗した（文言を変更。番号は同じ） |
| gfmd err | `inode I:G: cannot record the writing host: ERROR` | 書き込みホストの記録を追加、更新、削除できなかった（メモリ不足、DB のエラーなど）。次のフェイルオーバーで、この書き込みが引き継がれないか、古い記録が引き継がれる（古い記録は `the gfsd does not claim them` などの理由で放棄される） |
| gfmd err [1004023] | `inode I:G modification on HOST is obsolete, the host does not have a replica of the file any more, current generation G2` | gfmd との再接続後に届いた書き込みのクローズを拒否した。そのホストの複製は、すでに無効にされ、ファイルから外されている。その書き込みは反映されず、gfsd が `/lost+found` に登録する |
| gfsd warning | `inode I:G: what was written is not reflected to the file, it is saved as /lost+found/X-HOST` | 再接続後のクローズが拒否された、または世代の更新で衝突した。書き込んだ内容を `/lost+found` に登録した。内容を確認し、必要なら利用者に渡す |
| gfmd err [1003624] | `replica_check: I:G:USER: lost all replicas` | 有効な複製が 1 つもない。解決するまで繰り返し出る |
| gfmd warning [1003485] | `inode I:G on HOST: invalid metadata deleted` | gfsd が「複製の実体がない」と報告し、gfmd が複製の登録を外した |
| gfmd notice [1003558] / warning [1003557] | `I:G on HOST: invalid file replica(, rejected)` | スプールチェックが見つけたファイルは有効な複製ではない |
| gfmd notice [1003497] | `inode I:G on HOST -> I2:G2: moved to lost+found` | スプール上のファイルを `/lost+found` に登録した |
| gfsd notice [1003528] | `(I:G): size mismatch, moved to /lost+found/X-HOST` | メタデータとサイズが合わないファイルを `/lost+found` に移した |
| gfsd warning [1003529] | `unknown file is found: registered to /lost+found/X-HOST` | メタデータにないファイルを `/lost+found` に登録した |
| gfsd warning | `I:G: a file which gfmd does not know was in the spool ..., moved to /lost+found/X-HOST` | スプール上の名前を使う前に、そこにあった gfmd が知らないファイルを `/lost+found` に登録した。内容を確認する |
| gfsd warning | `I:G: a file which gfmd does not know was in the spool ..., moved to PATH, it will be registered ... at the next spool_check` | 同上。その場では登録できないので、スプールの最上位ディレクトリに移した。括弧内は理由。次回の起動時のスプールチェックが `/lost+found` に登録する |
| gfsd warning | `I:G: a file which gfmd does not know was in the spool, it was moved to /lost+found, but its replica cannot be registered now (ERROR), it will be registered at the next spool_check` | `/lost+found` のエントリへの名前の変更のあと、複製の登録だけが失敗した。次回の起動時のスプールチェックが複製として登録する。内容を確認する |
| gfsd warning | `I:G: a file which gfmd does not know was in the spool, it is not registered to /lost+found now (N files were moved in a row), moved to PATH, it will be registered at the next spool_check` | `/lost+found` への登録（スプールチェックを含む）で、移動先にも gfmd が知らないファイルがあり、それが N 回続いた。残りはスプールの最上位ディレクトリに移した。スプールチェック中なら、多くの場合は続けて最上位ディレクトリを調べるときに、それ以外は次回の起動時のスプールチェックが `/lost+found` に登録する |
| gfsd notice | `PATH: a file which gfmd does not know, moved here by gfsd, is not deleted; it is registered to /lost+found, when spool_check_level is lost_found` | `spool_check_level delete` のスプールチェックが、スプールの最上位ディレクトリに移されたファイルを見つけた。削除せずに残す。`lost_found` にして gfsd を再起動すると登録される |
| gfsd info | `I:G: a file which gfmd does not know was in the spool, it has the same size and the same checksum as the file which is replicated now, used as the replica without receiving it` | 複製の受け取り先に、同じ内容のファイルが残っていた（フェイルオーバーで記録されなかった複製）。チェックサムで確かめ、受け取らずにそのまま複製として使った。対応は不要 |
| gfsd info | `I:G: a file which gfmd does not know was in the spool, it has the same content as the replica which is received now, removed` | 複製の受け取り先に、同じ内容のファイルが残っていた（フェイルオーバーで記録されなかった複製）。対応は不要 |
| gfsd info | `I:G: a file which gfmd does not know was in the spool, it has the same content as the first S bytes of the replica which is received now, removed` | 同上。残っていたのは、複製の先頭部分と同じ内容のファイル（フェイルオーバーで中断した複製）。対応は不要 |
| gfsd error | `I:G: a file which gfmd does not know was in the spool (S bytes), it cannot be moved [nor registered to /lost+found (理由)], and was replaced by the file which is closed now` | クローズの名前の変更先にあったファイルを、スプールの最上位ディレクトリに移せず、`/lost+found` にも登録できなかった。内容は失われた。括弧の部分のない形は、開けなかったファイルや、1 回のクローズで 2 つ目に見つかったファイルを、移せなかった場合（登録は試みない） |
| gfsd error | `I:G: a file which gfmd does not know is in the spool (S bytes), it cannot be moved, and is overwritten by the replica which is received now` | 複製の受け取り先にあったファイルを、スプールの最上位ディレクトリに移せなかった（原因は直前のエラー。`[1004495]`、`... are all in use`、`... cannot be moved: open(...)` など）。内容は失われた |
| gfsd error | `FILE: cannot rename to NEWFILE: a file which gfmd does not know is there: 理由` | /lost+found への登録先のパス名に gfmd が知らないファイルがあり、それを退避できなかった。登録するファイルは元の場所に残る。理由が `already exists` の場合、退避できなかった原因は直前のエラー（`... are all in use` など）にある |
| gfsd error | `inode I:G: cannot be copied, a file which gfmd does not know is at the destination: 理由` | 同上。コピーによる登録の場合 |
| gfsd error | `DIAG: PATH cannot be moved, because NAME and the names with -1 to -99 appended are all in use, move inconsistent file manually` | スプールの最上位ディレクトリに移そうとしたが、移す先の名前 `NAME` と、番号を付けた名前がすべて使われていた。`PATH` は移せず、続くメッセージの場面に従って残るか失われる。最上位ディレクトリのファイルを確認して整理する |
| gfsd error | `DIAG: PATH cannot be moved: open(NAME), move inconsistent file manually: 理由` | 同上。移す先の名前を確保できなかった |
| gfsd info | `copy_to_lost_found: I:G: gfmd does not know the file, removed after the copy to /lost+found` | gfmd にクローズを断られたファイルを `/lost+found` にコピーしたあと、スプールの元のファイルを削除した（「制限事項と注意点」の最後の項目）。対応は不要 |
| gfsd error | `copy_to_lost_found: I:G: cannot move ASIDE back to PATH: 理由` | 上の削除のために最上位ディレクトリに移したファイルが、削除の対象ではなかった（別の処理が置いたファイルだった）が、元の名前に戻せなかった。ファイルは `ASIDE` に残り、次回の起動時のスプールチェックが `/lost+found` に登録する |
| gfsd error | `DIAG: I:G: a file which gfmd does not know is in the spool: open(PATH): 理由` | スプール上の名前を使う前に、そこにあった gfmd が知らないファイルを開けなかった。クローズのときは、スプールの最上位ディレクトリに移せれば移し（直後に `moved to PATH, it will be registered to /lost+found at the next spool_check`）、移せなければ置き換わる（`... was replaced by the file which is closed now`）。作成のときは、そのオープンが失敗する |
| gfsd warning（以前の [1004496]） | `DIAG: I:G: the file exists in two spool roots right after it was created (another process may be creating the same file, or a file which gfmd does not know remains), the file created now is moved to PATH` | スプールディレクトリが複数ある場合だけ。作成（新規作成、`/lost+found` 用のコピー）の直後に、同じ inode 番号と世代のファイルが別のスプールディレクトリにもあった。作ったほうを最上位ディレクトリに移し、その操作はエラーになる。gfmd は同じファイルの作成を同時に指示しないので、通常は、移せなかった gfmd が知らないファイルが残っている場合。最上位ディレクトリと、もう一方のファイルを確認する |
| gfsd error [1004498] / [1004499] | `DIAG: I:G: the file exists in two spool roots right after the replica was opened (another process may be creating the same file, or a file which gfmd does not know remains), the replication fails` | 同上。複製の受け取り（`GFS_PROTO_REPLICA_ADD_FROM`、gfmd の依頼）で、その複製は失敗する |
| gfsd warning [1000484] | `fd F: stat failed at close: ERROR` | クローズのとき、スプール上のファイルの `fstat` が失敗した。開いているファイルなので、通常はディスクの入出力エラー。サイズと更新時刻をファイルから取り直さずにクローズを続ける。クライアントのクローズは、このエラーで失敗する（クローズが遅延した場合は `close delayed until read-only mode is disabled`）。ディスクとそのホストの複製を確認する |

## 管理者の対応

### まず確認すること

1. gfmd のログで、対象の inode 番号の最後の行を見ます。`inode_generation_fhstat_result` の行で、`the file has what was written` または `reverted to` を含むものがあれば解決済みです（`the file cannot be read until read_only mode is disabled` は、読み出し専用モード中の問い合わせ結果で、まだ解決していません）。
2. 保留開始の行（`the gfsd will be asked what it has`）のあとに解決の行がなければ、保留が続いています。書き込みホストの gfsd が動いているか確認し、止まっていれば起動します。gfsd が gfmd に接続すると問い合わせが行われます。
3. ファイルの状態は次のコマンドで確認できます。

```
$ gfstat <path>        # Inode, Gen, Size, Ncopy
$ gfwhere -al <path>   # 複製のあるホストと状態
```

保留中は `gfwhere` が `no such object` を返し、読み出しはエラーになります。これは一時的なもので、解決すれば読めるようになります。

### 状況ごとの対応

| 状況 | ファイルの内容 | 対応 |
| --- | --- | --- |
| `the file has what was written` で解決した | 書き込んだ内容 | 不要 |
| `reverted to G-1: the file keeps the previous content` で解決した | 前の内容 | 利用者に、書き込みが反映されていないことを伝える。書き込んだ内容が必要なら下の手順で取り出す |
| gfsd がクローズせず終了し、複製が無効にされた（`is abandoned`） | 他の複製の内容（前の内容） | 同上 |
| 保留が続いている | 一時的に読めない | 書き込みホストの gfsd を起動する。ホストを復旧できない場合は下の「書き込みホストを復旧できない場合」を参照 |
| `lost all replicas` が出続ける、または `the file has no replica` | 複製なし | 下の手順で `/lost+found` から復旧する |

### gfmd の再起動・フェイルオーバー時に保留中だったファイルを調べる

保留の状態は gfmd のメモリにだけあるので、再起動またはフェイルオーバーした gfmd は、どのファイルが保留中だったかを覚えていません。再起動後のメタデータにも、通常のファイルと区別できる印はありません。`lost all replicas` が出る前に対象を知るには、停止する前の gfmd のログを調べます。

1. 停止した gfmd のログから、保留の開始の行と解決の行を取り出します。フェイルオーバーの場合は、停止した側のホストのログを見ます。

    ```
    $ grep -e 'the gfsd will be asked what it has' -e 'the file has what was written' -e 'reverted to' -e 'the file has no replica' <gfmd のログ>
    ```

2. 保留の開始の行（`inode I:G: ... the gfsd will be asked what it has`）があり、その後に同じ inode 番号の解決の行（`the file has what was written`、`reverted to`、`the file has no replica` のいずれか）がないものが、保留中だったファイルです。`I` が inode 番号、`G` が世代番号です。読み出し専用モードの間に失敗したファイルは、チェックサムもメタデータに残っていることがあります。`the checksum is removed only from memory` の行と、読み出し専用モードの切り替えの行（`config changed by (USER@HOST): read_only enabled` または `disabled`）も合わせて確認します（ケース 8）。
3. inode 番号からパス名を調べます。メタデータサーバ上で、root 権限で実行します。

    ```
    # gffilepath <inode番号>
    ```

    ハードリンクが複数あるファイルでは、すべてのパス名が一行に一つずつ表示されます。ファイル数の多いファイルシステムでは時間がかかります。詳しくは gffilepath(8) を参照してください。

4. 複製の実体は、各ファイルシステムノードのスプールにあります。スプール・ディレクトリからの相対パスは次のコマンドで分かります。書き込んだ内容は書き込みホストの世代 G または G-1、前の内容は他のホストの世代 G-1 です。

    ```
    $ gfspoolpath -I <inode番号>:<世代番号>
    ```

    このコマンドは引数から計算するだけなので、どのホストでも実行できます。詳しくは gfspoolpath(8) を参照してください。

5. 対象のファイルは、放置すると読み出しやスプールチェックのたびに複製が外され、複製なしになります（ケース 8）。それまでの間、書き込みホストからは書き込んだ内容の一部が読めることがあります（ケース 8）。書き込みホストの gfsd を再起動すると、その複製は `/lost+found` に移り、誤った内容は読めなくなります。利用者に知らせ、「複製なしになったファイルを復旧する」の手順で、残したい内容を書き戻します。

### 書き込み途中の内容を取り出す

前の内容に戻った場合や、複製が無効にされた場合、書き込み途中の内容は書き込みホストのスプールに残っています。

1. 書き込みホストの gfsd を再起動します。起動時のスプールチェックがそのファイルを `/lost+found` に移します（`spool_check_level` が `lost_found` の場合。既定値です）。
2. `/lost+found` のファイル名は、inode 番号と世代番号から求められます。

    ```
    $ printf "/lost+found/%016X%016X-%s\n" <inode番号> <世代番号> <ホスト名>
    $ gfls -l /lost+found | grep -i $(printf "%016X" <inode番号>)
    ```

3. 内容を確認し、必要なら利用者に渡します。`/lost+found` の操作には gfarmroot 権限が必要です。

名前の変更に失敗したケース（ケース 3）では、gfsd の再起動なしに、その場で `/lost+found` に登録されています。

gfsd を再起動する前に、スプール上の同じ名前が別のファイルや次の更新で使われた場合も、Gfarm 2.8.14 以降の gfsd はその場で `/lost+found` に登録するか、スプールの最上位ディレクトリに移します（「スプールに残ったファイルと同じ名前が、gfsd の再起動より前に使われた」を参照）。gfsd のログで `a file which gfmd does not know` を探してください。最上位ディレクトリに移ったファイルは、次回の起動時のスプールチェックが登録し、`[1003529] unknown file is found: registered to /lost+found/X-HOST` が出ます（登録できない場合は `[1003526] PATH cannot be moved to /lost+found/X-HOST: 理由`）。`/lost+found` の名前は上と同じ形式です。

スプールチェックを無効にしている場合（`spool_check_level disable`）は、gfsd の再起動で `/lost+found` に移らず、無効にされた複製は削除されます。必要な場合は、再起動の前にスプールから直接コピーしてください。

### 複製なしになったファイルを復旧する

gfmd の再起動やフェイルオーバーが重なった場合（ケース 8）や、複製が 1 つのファイルで複製が見つからなかった場合です。複製の実体は削除されていないので、`/lost+found` から戻せます。

1. gfmd のログから対象の inode 番号と世代番号を調べます（`lost all replicas` の行の `I:G`）。パス名が分からない場合は、メタデータサーバ上で root 権限で `gffilepath <inode番号>` を実行して調べます。
2. その inode 番号で `/lost+found` を探します。前の内容（世代 G-1）と書き込んだ内容（世代 G）の両方があることがあります。ホスト名と世代番号で区別し、内容を確認して、どちらを戻すか決めます。
3. まだスプールに残っている世代のファイルがあれば、そのホストの gfsd を再起動すると `/lost+found` に移ります。
4. 元のパスに書き戻します。

    ```
    $ gfexport /lost+found/<ファイル名> | gfreg - <元のパス>
    ```

    この方法は inode、所有者、モードを保ったまま内容を書き戻し、複製も作り直されます。

5. 戻したあと、`/lost+found` の不要なファイルを削除します。

### 書き込みホストを復旧できない場合

保留中のまま書き込みホストが故障して戻らない場合、そのホストを `gfhost -d` で削除すると、gfmd は前の内容に戻します（ケース 7）。

## 制限事項と注意点

- **保留の状態は gfmd のメモリにだけあります。** 次の 3 つが重なると手動の復旧が必要になります（ケース 8）: 複製が 2 つ以上あるファイルで世代更新が失敗する、gfsd にすぐ問い合わせられない、その間に gfmd が再起動またはフェイルオーバーする。読み出し専用モードの間は確定できないので、その間の gfmd の再起動やフェイルオーバーでも同じことが起きます。このときは、まれに前の内容のチェックサムがメタデータに残ります（ケース 8）。その後、書き込みホストの gfsd を再起動するまで、そのファイルは書き込んだ内容の一部を返すことがあります。保留中だったファイルは、停止前の gfmd のログから調べます。
- **gfsd に問い合わせられないのは次の場合です。** 書き込みホストが停止している。または、別のクライアントがそのファイルを書き込みで開いたままにしている（最後の書き込みがクローズするまで問い合わせを待ちます）。
- **保留中は読めません。** 読み出し、複製作成（`gfrep`、自動複製）は一時的にエラーになります。書き込みホストが停止している間は、追記など既存の内容を開いて書き込む操作もエラーになります（`no space` と表示されることがありますが、容量とは無関係です。新しい gfmd では `no filesystem node` になります）。削除、名前の変更、モードの変更はできます。`gfreg` のように内容を作り直す上書きもでき、成功するとその内容で確定します。
- **前の内容に戻す処理が延期されることがあります。** 同じ世代の複製の削除が別のホストで残っている間は戻せません。削除先のホストが停止していると、そのホストが戻るまで読めない状態が続きます。データは失われません。
- **保留しない場合があります。** gfmd の停止処理中、同じホストで別のプロセスがその複製を書き込み中のとき、他に有効な複製がないときです。
- **gfmd が読み出し専用モードの間は確定しません。** 読み出し専用モードではメタデータを更新できないため、保留と gfsd への問い合わせだけを行い、結果をログに出します。確定は読み出し専用モードの解除時に、もう一度問い合わせてから行います。それまでそのファイルは読めません（`resource temporarily unavailable`）。
- **読み出し専用モードの間に gfsd がクローズせず終了した場合、複製を無効にするのは解除時です（ケース 5）。** それまでは gfmd のメモリ上で読み出しの対象から外しているだけです。解除前に gfmd が再起動またはフェイルオーバーすると、この状態は失われ、書き換えられた可能性のある複製が有効なまま残ります。その gfsd を再起動するまで、どの複製を読むかによって、書き込んだ内容（メタデータのサイズまで）と前の内容のどちらかが読めます。書き込みでサイズが変わっていれば、gfsd の再起動時のスプールチェックがその複製を `/lost+found` に移します。サイズが同じ場合は検出されません。
- **読み出し専用モードの間のクローズは、成功を返しても、gfsd の停止で完了しないことがあります（ケース 9）。** 遅延中のクローズは gfsd のメモリにだけあります。解除前に gfsd が強制終了されると、ケース 5 と同じ結果になります。読み出し専用モードは、書き込み中のファイルがないときに有効にしてください。
- **gfsd の再起動で内容が動きます。** 無効にされた複製は、その gfsd を再起動するまでスプールに残り、再起動で `/lost+found` に移ります。gfmd を再起動すると、この「残しておく」指定も失われ、通常どおり削除されます。必要な内容は gfmd を再起動する前に取り出してください。
- **スプールに残った gfmd が知らないファイルは、gfsd の再起動より前に動くことがあります。** 同じ inode 番号と世代の名前が使われると、Gfarm 2.8.14 以降の gfsd は `/lost+found` かスプールの最上位ディレクトリに移します。Gfarm 2.8.13 以前の gfsd では、黙って上書きされるか、新しいファイルの内容として読めてしまいます。スプールの最上位ディレクトリに移ったファイルが `/lost+found` に入るのは、その gfsd の次回の起動時です（`spool_check_level` が `lost_found` の場合）。`spool_check_level` が `delete` の場合も、このファイルは削除せず、notice を出して残します。`display` の場合はログ（`invalid file`）を出すだけ、`disable` の場合は何もせず、どちらも最上位ディレクトリに残るので、管理者が対応します。
- **書き込み中の新しいファイルの内容は、`/lost+found` にコピーされ、書き込みは失敗します。** 新規作成したファイルに書き込んでいる途中でフェイルオーバーが起こり、「このホストに複製がある」という記録だけが新しいマスターに届いていなかった場合です。クライアントの開き直しの前に、gfsd はそのファイルをクローズしますが、gfmd はこのホストの複製を知らないので拒否し、gfsd はそれまでに書かれた内容を `/lost+found` にコピーします（以前からの動作。メッセージ `what was written is not reflected to the file` は 2.8.14 から）。開き直しはエラーになり、クライアントには書き込みの失敗として返ります。gfmd が `/lost+found` のエントリに、そのファイルと同じ inode 番号と世代を割り当てた場合は、コピーせずに、そのファイルをそのままエントリの複製にします。それ以外は、コピーのあと、gfmd がこのホストのその複製を知らなければ、gfsd はスプールの元のファイルを削除します（info `copy_to_lost_found: I:G: gfmd does not know the file, removed after the copy to /lost+found`）。ただし、その前に別の処理が同じ名前を使って元のファイルを最上位ディレクトリに退避した場合は削除されず、`/lost+found` の同じ名前がコピーに使われているので登録もできずに、最上位ディレクトリに残ります（中身はコピーと同じなので、確認して削除してください）。Gfarm 2.8.13 以前の gfsd は元のファイルを残すので、起動のたびにスプールチェックが同じ名前で登録しようとしてエラー（`[1003526] ... already exists`）になり、同じ inode 番号と世代の名前が使われると、`/lost+found` に同じ内容がもう一度入ることがあります。メタデータの更新が失われないようにすることが根本の対策です（#1413）。
