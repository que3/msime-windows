{ 升级时换数据目录，旧目录里的用户配置要搬到新目录。这里是搬之前的冲突检查、重试时的去重，
  以及搬不动时该不该中止安装的判断；msime_setup.iss 的 NextButtonClick、PrepareToInstall 和
  MigrateUserDataDir 调用它们。单独放一个文件，installer/tests/config-migration.ps1 的探针
  安装器才能原样复用同一份代码。}

function SameFileContent(const A, B: String): Boolean;
begin
  try
    Result := CompareText(GetSHA256OfFile(A), GetSHA256OfFile(B)) = 0;
  except
    Result := False;
  end;
end;

function MigratedFileConflicts(const OldDir, NewDir, FileName: String): Boolean;
begin
  Result :=
    FileExists(AddBackslash(OldDir) + FileName) and
    FileExists(AddBackslash(NewDir) + FileName) and
    (not SameFileContent(AddBackslash(OldDir) + FileName, AddBackslash(NewDir) + FileName));
end;

{ 迁移前先检查冲突。迁移时再次检查，防止目录内容在停机期间改变。
  两份内容相同说明上次迁移已经复制过去、只是没删掉源文件，重试时不算冲突。}
function ConfigMigrationProblem(const OldDir, NewDir: String): String;
begin
  Result := '';
  if (OldDir = '') or (CompareText(OldDir, NewDir) = 0) or
     (not DirExists(OldDir)) then
    Exit;
  if MigratedFileConflicts(OldDir, NewDir, 'config.toml') then
    Result := '目标数据目录已有 config.toml，不能覆盖原有配置。请选择其他数据目录。';
end;

{ 冲突检查通过后两份还同时存在，只能是上次迁移留下的相同副本，删掉源文件再搬。}
procedure DropMigratedConfigCopy(const OldDir, NewDir: String);
begin
  if FileExists(AddBackslash(OldDir) + 'config.toml') and
     FileExists(AddBackslash(NewDir) + 'config.toml') then
    DeleteFile(AddBackslash(OldDir) + 'config.toml');
end;

{ 旧配置没搬过去，新目录就会装上出厂配置，用户改过的设置会被悄悄换成默认值，所以必须中止安装。}
function ConfigMigrationFailure(const OldDir, NewDir: String): String;
begin
  Result := '';
  if FileExists(AddBackslash(OldDir) + 'config.toml') and
     (not FileExists(AddBackslash(NewDir) + 'config.toml')) then
    Result :=
      '无法把用户配置从 ' + OldDir + ' 移动到 ' + NewDir + '。' + #13#10 +
      '请确认输入法相关进程已全部退出、目标磁盘可写，然后重试安装。' + #13#10 +
      '你的配置仍留在 ' + OldDir + '，本次安装没有改动它。';
end;
