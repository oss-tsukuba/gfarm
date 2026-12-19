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
gfsd <notice> [1003529] unknown file is found: registered to /lost+found/X-HOST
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

書き込み中の gfsd プロセスが異常終了した、またはホストごと落ちた場合です。世代は進んでいませんが、複製が途中まで書き換えられている可能性があります。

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
gfsd <notice> [1003529] unknown file is found: registered to /lost+found/X-HOST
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

これも書き込んだ内容が失われる場面ではありませんが、関連する動作としてまとめます。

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
gfsd <info> failover signal: inode I:G: claimed as write-opened
```

知らせた gfsd のプロセスの接続が切れると、gfmd は 30 秒待ちます。フェイルオーバーの直後は、生きている gfsd のプロセスが接続し直すことがあるためです（接続エラーで接続し直したあとに、フェイルオーバーの通知でもう一度接続し直す場合）。そのプロセスがもう一度知らせてくれば、書き込みはそのまま続きます。知らせてこなければ、プロセスがクローズせずに終了したものとして、ケース 5 と同じ処理（放棄、または複製が 1 つなら問い合わせ）になります。

```
gfmd <info> inode I:G: gfsd on HOST was disconnected without closing the file which it claimed, N writer(s) will be abandoned unless claimed again in 30 seconds
gfmd <notice> inode I:G: N recovered writer(s) on HOST are abandoned, since the gfsd process was disconnected without closing the file
```

引き継いだ書き込みに対応する gfsd のプロセスが見つからない場合も、ケース 5 と同じ処理になります。理由はログの末尾に出ます。

```
gfmd <notice> inode I:G: N recovered writer(s) on HOST are abandoned, since REASON
```

| REASON | 場面 | 時期 |
| --- | --- | --- |
| `the host is disconnected` | gfsd が知らせる前に、書き込みホストとの接続が切れた（Gfarm 2.8.13 以前の gfsd は知らせないので、接続が切れると常にこうなる） | 10 秒以内 |
| `the host is not connected` | 書き込みホストが新しいマスターに接続しない | マスターになってから `metadb_server_heartbeat_interval` の 2 倍（既定 360 秒）後 |
| `the host is removed` | 書き込みホストを `gfhost -d` で削除した（知らせたプロセスの分も含む） | 削除時 |
| `the gfsd does not claim them` | 書き込みホストは接続したが、どのプロセスも知らせてこない（gfmd の停止中に gfsd のプロセスが終了した、記録が古い、など） | マスターになってから `metadb_server_heartbeat_interval` の 2 倍（既定 360 秒）後 |
| `the gfsd process was disconnected without closing the file` | 知らせた gfsd のプロセスの接続が切れ、もう一度知らせてこない（プロセスが終了した） | 接続が切れてから 30 〜 40 秒後 |

それまでの間、そのファイルの書き込みは記録されたホストに限られます。放棄のあとに gfsd のプロセスがクローズしてきた場合、ファイルがその間に変更されていなければ、複製は有効に戻ります。

放棄のあとにファイルが別のホストで更新されていた場合は、遅れて届いたクローズを拒否します。受け付けると、古い内容に書き足したものが新しい更新を置き換えてしまうためです。書き込んだ内容は反映されず、gfsd が `/lost+found` に登録します。

```
gfmd <err> inode_file_handle_update: inode I:G modification on HOST is obsolete, the file was updated on another host at generation G1, current generation G2
gfsd <warning> inode I:G: what was written is not reflected to the file, it is saved as /lost+found/X-HOST
```

同じホストの別のプロセスが更新していた場合は拒否しません（同じ複製に書き込んでいるので、内容は失われません）。放棄したことは gfmd のメモリにだけあるので、そのあとに gfmd がもう一度再起動またはフェイルオーバーすると、この確認は行われません。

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
- Gfarm 2.8.13 以前の gfmd がマスターになった場合は、引き継ぎません（以前の動作）。記録（拡張属性 `gfarm.writing_host`）は更新も削除もされずに残ります。その間、`gfxattr -l` などの一覧に名前が出ますが、取得・設定・削除はできません（`operation not supported`）。あとで 2.8.14 以降の gfmd がマスターになると、記録の世代番号がファイルの世代番号と違うもの（その間に更新されたファイル）は古い記録として引き継がずに削除し、`the record of the writing host is stale or invalid, removed` を出します。世代番号が同じもの（書き込み中のまま、または書き込まずにクローズした）は引き継ぎ、書き込みが残っていなければ上の表の `the gfsd does not claim them` の理由で解除されます（2.8.13 以前の gfsd のホストでは、gfsd を再起動するまで解除されません）。
- 書き込みで開いたが書き込まなかったファイルも引き継がれます。Gfarm 2.8.14 以降の gfsd は、クローズのときに解除を知らせます。Gfarm 2.8.13 以前の gfsd は知らせないので、そのホストとの接続が切れる（gfsd を再起動する）まで解除されません。その間、そのファイルの書き込みはそのホストに限られ、複製の作成は行われません。gfmd は、マスターになってから 360 秒（既定）後に残っているものを `inode I:G: N recovered writer(s) on HOST remain, they are not released if the file was closed without a write, since the gfsd is Gfarm 2.8.13 or older. restart the gfsd to release them, if the file is not being written` で知らせます。書き込み中のプロセスの分も出るので、そのファイルが書き込み中でないことを確かめてから gfsd を再起動してください。拡張属性を削除して解除することはできません。
- フェイルオーバーの通知が gfsd に届かず、gfsd のプロセスが gfmd に何も要求しないまま 360 秒（既定）たつと、プロセスが動いていても上の表の `the gfsd does not claim them` の理由で解除されます。そのあとのクローズで、ファイルがその間に変更されていなければ、複製は有効に戻ります。
- 旧マスターが成功を返した更新が新しいマスターに届いていない場合（同期スレーブの時間切れ、非同期スレーブの昇格）は、記録も失われ、以前と同じ動作になります。
- gfmd を通常の手順で停止すると、オープン中に削除されたファイルは停止時に削除されます（以前からの動作）。異常終了のあとに gfmd をマスターとして起動した場合も、起動時に削除されます（以前からの動作。フェイルオーバーでの昇格では削除されません）。そのファイルに書き込んでいたプロセスのクローズは失敗し、内容は `/lost+found` に移ります。

## ログメッセージ一覧

管理者の対応が必要なものは warning 以上、不要なものは notice 以下で出ます。復旧の作業が必要なのは、`lost all replicas` が出続ける場合と、`the file has no replica` が出た場合です。`has not been confirmed for T seconds` が出た場合は、保留が解決していないので原因を取り除きます。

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
| gfmd warning [1005933] | `gfsd on USER@HOST was disconnected without closing write-opened file ... the replica on the host may be modified and is abandoned, the file keeps the content of the other replicas ...` | gfsd がクローズせず終了。書き込みホストの複製を無効にした | 書き込み途中の内容が必要なら、HOST の gfsd を再起動して `/lost+found` から取り出す |
| gfmd notice | `gfsd on USER@HOST was disconnected without closing write-opened file ... it is not read in read_only mode, and is abandoned when read_only mode is disabled` | 読み出し専用モード中に gfsd がクローズせず終了。書き込みホストの複製を読み出しの対象から外した。解除時に無効にする | 不要 |
| gfmd warning | `inode_replica_abandon_pending_read_only_disabled: inode I:G: the replica on HOST which may be modified is abandoned ...` | 読み出し専用モードの解除時に、上の複製を無効にした | 書き込み途中の内容が必要なら、HOST の gfsd を再起動して `/lost+found` から取り出す |
| gfmd warning | `inode_replica_abandon_pending_read_only_disabled: inode I:G: the replica on HOST which may be modified cannot be abandoned, it is valid again, run gfspooldigest` | 解除時に無効にできなかった（他に有効な複製がなくなった場合など）。複製は有効に戻した | `gfspooldigest` で内容を確認する |
| gfsd info | `GFS_PROTO_CLOSE_WRITE: inode I:G: the close is delayed until read_only disabled` | 読み出し専用モードの間に書き込んだファイルをクローズした。gfsd がクライアントに遅延を返した。クライアントのクローズは `close delayed until read-only mode is disabled` で失敗し、gfsd が解除後に完了させる（ケース 9） | 不要。クライアントのユーザーは、解除後にファイルを確認する |
| gfsd info | `inode I:G: the delayed close is completed` | 遅延していたクローズが完了した | 不要 |
| gfsd info | `inode I:G: the checksum calculated by a read is not set in read_only mode` | 読み出し専用モードの間に、チェックサムのないファイルを最後まで読み出してクローズした。gfmd が断るので、計算したチェックサムは設定しない（ケース 9） | 不要。チェックサムはその後の読み出しのときに設定される |
| gfsd warning | `inode I:G: the delayed close failed: ERROR` | 遅延していたクローズが失敗した。クライアントには伝わらない | ケース 1〜4 と同じく、gfmd のログで結果を確認する |
| gfmd notice [1005912] | `the gfsd on HOST is closing the file, the replica which was abandoned is valid again` | 接続が切れただけだった。無効にした複製を戻した | 不要 |
| gfmd notice [1005915] | `HOST was removed before the gfsd reported whether the replica of generation G exists, reverted to G-1` | 保留中に書き込みホストが削除された。前の内容に戻した | 不要 |
| gfmd warning [1005914] | `inode I:G: the replica on HOST has not been confirmed for T seconds ...` | 保留や問い合わせ待ちが 10 分以上続いている。保留中のファイルは読めない | HOST の gfsd が停止していれば起動する。接続済みなら、書き込みで開いたままのクライアントや、停止中の他ホストを確認する |
| gfmd notice [1005934] | `gfsd on USER@HOST was disconnected without closing write-opened file ... might be modified, the gfsd will be asked about the replica` | gfsd がクローズせず終了。複製が 1 つなので、gfsd にサイズを問い合わせる | 不要 |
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
| gfmd warning [1004354] | `gfsd on USER@HOST was disconnected without closing write-opened file ... might be modified, run gfspooldigest` | gfsd がクローズせず終了したが、複製を無効にできず、gfsd にも問い合わせない（別の書き込みがある、など） |
| gfmd notice | `the writers of N file(s) are recovered` | マスターになった gfmd が、書き込み中の状態を引き継いだ（ケース 10） |
| gfmd notice | `inode I:G: N recovered writer(s) on HOST are abandoned, since REASON` | 引き継いだ書き込みを、クローズされないまま解除した（ケース 10） |
| gfmd info | `inode I:G: gfsd on HOST was disconnected without closing the file which it claimed, N writer(s) will be abandoned unless claimed again in 30 seconds` | 書き込みを知らせた gfsd のプロセスの接続が切れた。接続し直して知らせてくれば続く。知らせてこなければ、30 〜 40 秒後に上の `are abandoned` が出る |
| gfmd notice | `inode I:G: the record of the writing host is stale or invalid, removed` | 記録が古い（記録のあとにファイルが更新された、ホストや複製がない）ので引き継がなかった（ケース 10） |
| gfmd notice | `inode I:G: N recovered writer(s) on HOST remain, ... restart the gfsd to release them, if the file is not being written` | 2.8.13 以前の gfsd のホストに、引き継いだ書き込みが残っている（ケース 10 の注意点） |
| gfsd info | `inode I:G: claimed as write-opened` | gfsd が、書き込みで開いているファイルを新しいマスターに知らせた（ケース 10） |
| gfmd err [1004023] | `inode I:G modification on HOST is obsolete, the host does not have a replica of the file any more, current generation G2` | gfmd との再接続後に届いた書き込みのクローズを拒否した。そのホストの複製は、すでに無効にされ、ファイルから外されている。その書き込みは反映されず、gfsd が `/lost+found` に登録する |
| gfmd err | `inode I:G modification on HOST is obsolete, the file was updated on another host at generation G1, current generation G2` | 同上。引き継いだ書き込みを放棄したあと、ファイルが別のホストで更新されていた（ケース 10） |
| gfsd warning | `inode I:G: what was written is not reflected to the file, it is saved as /lost+found/X-HOST` | 再接続後のクローズが拒否された。書き込んだ内容を `/lost+found` に登録した。内容を確認し、必要なら利用者に渡す |
| gfmd err [1003624] | `replica_check: I:G:USER: lost all replicas` | 有効な複製が 1 つもない。解決するまで繰り返し出る |
| gfmd warning [1003485] | `inode I:G on HOST: invalid metadata deleted` | gfsd が「複製の実体がない」と報告し、gfmd が複製の登録を外した |
| gfmd notice [1003558] / warning [1003557] | `I:G on HOST: invalid file replica(, rejected)` | スプールチェックが見つけたファイルは有効な複製ではない |
| gfmd notice [1003497] | `inode I:G on HOST -> I2:G2: moved to lost+found` | スプール上のファイルを `/lost+found` に登録した |
| gfsd notice [1003528] | `(I:G): size mismatch, moved to /lost+found/X-HOST` | メタデータとサイズが合わないファイルを `/lost+found` に移した |
| gfsd notice [1003529] | `unknown file is found: registered to /lost+found/X-HOST` | メタデータにないファイルを `/lost+found` に登録した |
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
