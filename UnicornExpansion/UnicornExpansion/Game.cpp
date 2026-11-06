#include "Game.h"

#include <fstream>
#include <sstream>
#include <map>
#include <math.h>
#include <optional>
#include "HelperCppClasses/StringTools.h"
#include "ComponentUnicorn.h"
#include "ComponentHarvester.h"
#include "ComponentResource.h"
#include "ComponentAttacker.h"
#include "ComponentDetoxer.h"
#include "ComponentHealer.h"
#include "ComponentMeleeEnemy.h"
#include "ComponentEnemyTarget.h"
#include "ComponentEnemy.h"
#include "ComponentPortal.h"
#include "ComponentMachine.h"
#include "ComponentAcademy.h"
#include "ComponentEnemyLair.h"
#include "ComponentStore.h"
#include "ComponentHouse.h"
#include "ComponentAcidEnemy.h"
#include "FinderByBestDistance.h"
#include "UnitFactory.h"
#include "SeedStore.h"
#include "ScriptWrapper.h"
#include "ComponentClearFog.h"
#include <random>

GameUnit Game::staticemptyunit;

std::string prepLine(const std::string& str) {
	return trimString(clearLineFromBOM(clearStringFromEndl(str)));
}

bool Game::canWalkOnTerrain(Terrain terr)
{
	// Здесь можно расширить фунции территорий
	return (terr == Terrain::Ground) || (terr == Terrain::Road) || (terr == Terrain::Mud);
}

void Game::trySetUnderAttackEffect(GameUnit& unit)
{
	unit.setUnderAttack();
	if (!counter_under_attack.isActive()) {
		addGameEvent(AudioEffect::UnderAttack, unit.getView());
		counter_under_attack.upset(5.0f);
	}
}

Game::Game() {
	width = 0;
	height = 0;
	iswin = false;
	isfail = false;
	seed = 1029384756; // По умолчанию задано фиксированное число

	current_game = this;
	// Резервируем место для 1024 юнитов, чтобы они не перемещались в памяти
        // при push_back, поскольку это портит данные при добавлении
        // нового юнита внутри кода юнита (обработка действий)
	units.reserve(1024);
}

void Game::setDifficulty(Difficulty value)
{
	difficulty = value;
}

bool Game::loadMap(const std::string& filename) {
	std::map<char, Terrain> mapchars;
	mapchars['+'] = Terrain::Ground;
	mapchars['F'] = Terrain::Forest;
	mapchars['W'] = Terrain::Water;
	mapchars['R'] = Terrain::Road;
	mapchars['M'] = Terrain::Mud;

	std::string line;
	std::ifstream fin(filename);
	if (!fin.is_open()) return false;

	if (!std::getline(fin, line)) return false;
	line = prepLine(line);
	if (!isStringNumber(line)) return false;
	width = std::stoi(line);

	if (!std::getline(fin, line)) return false;
	line = prepLine(line);
	if (!isStringNumber(line)) return false;
	height = std::stoi(line);
		
	// Необходимо, чтобы сеть грибов была инициализирована до выполнения скриптов и до установки территории
	mushrooms.initByGame(this);

	map.setOutboundValue(Terrain::Ground);
	map.resizeAndFill(width, height, Terrain::Ground);
	
	for (int j = 0; j < height; j++) {
		if (!std::getline(fin, line)) return false;
		line = prepLine(line);

		for (int i = 0; i < width; i++)
			if (i < line.length()) {
				char c = line[i];
				if ((c >= '1') && (c <= '0' + MAX_MUSHROOMS)) {
					mushrooms.setMushrooms(i, j, c - '0');
					c = '+';
				}
				if (mapchars.count(c) > 0)
					map.setValue(i, j, mapchars[c]);
			}
	}
	
	fin.close();

	fog.setOutboundValue(true);
	fog.resizeAndFill(width, height, !jsonDevConfig["clearfog"].asBool());
	return true;
}

bool Game::loadConfigs() {
	Json::CharReaderBuilder readerBuilder;
	std::ifstream jsonFile1("configs/enemys.json", std::ifstream::binary);
	std::ifstream jsonFile2("configs/actions.json", std::ifstream::binary);
	std::ifstream jsonFile3("configs/units.json", std::ifstream::binary);
	std::ifstream jsonFile4("configs/components.json", std::ifstream::binary);
	std::string errors;

	if (!Json::parseFromStream(readerBuilder, jsonFile1, &jsonEnemys, &errors)) return false;
	if (!Json::parseFromStream(readerBuilder, jsonFile2, &jsonActions, &errors)) return false;
	if (!Json::parseFromStream(readerBuilder, jsonFile3, &jsonUnits, &errors)) return false;
	if (!Json::parseFromStream(readerBuilder, jsonFile4, &jsonComponents, &errors)) return false;

	return true;
}

bool Game::loadDeveloperConfig(const std::string& filename)
{
	Json::CharReaderBuilder readerBuilder;
	std::ifstream jsonFile(filename, std::ifstream::binary);
	std::string errors;
	if (!Json::parseFromStream(readerBuilder, jsonFile, &jsonDevConfig, &errors)) return false;
	return true;
}

bool Game::loadScript(const std::string& filename) {
	units.clear();
	decors.clear();
	allowedactions.clear();
	energy = 0.0f;
	tasks.clear();
	timerleft = 0;
	errmsg = std::nullopt;

	try {
		script_engine.clear();
		registerTypeGameInScript(script_engine);
		script_engine.compileFile(zetscript::String("userscripts/events.script"));
		script_engine.compileFile(zetscript::String(filename.c_str()));
		auto initMap = script_engine.bindScriptFunction<bool()>("initMap");
		funcvictory = script_engine.bindScriptFunction<bool()>("isVictory");
		funcdefeat = script_engine.bindScriptFunction<bool()>("isDefeat");
		funcupdate = script_engine.bindScriptFunction<void()>("Update");
		initMap();
	}
	catch (std::exception& e) {
		errmsg = std::string("Error script init\n")+e.what();
		return false;
	}
		
	// Пришлось добавить сюда, чтобы где-то инициализировало
	iswin = false;
	isfail = false;
	counter_under_attack.reset();
	counter_magic_overfill.reset();
	lasteventpos = std::nullopt;
	// Очистка лазеров
	lasers.clear();

	// Генерация декораций
	// Вся карта с землей минус две клетки в стороны
	Vector2D<bool> cells(width, height, true);
	for (int x = 0; x < width; x++)
		for (int y = 0; y < height; y++)
			if ((getMap(x, y) != Terrain::Ground) && (getMap(x, y) != Terrain::Mud))
				for (int dx = -2; dx <= 2; dx++)
					for (int dy = -2; dy <= 2; dy++)
						cells.setValue(x + dx, y + dy, false);

	// Строим список клеток подходящих
	std::vector<sf::Vector2i> list;
	for (int x = 0; x < width; x++)
		for (int y = 0; y < height; y++)
			if (cells.getValue(x, y)) list.push_back({ x,y });

	// Повторяем на размер карты / 100
	std::mt19937 gen(seed);
	for (int i = 0; i < (width * height) / 100; i++) {
		if (list.size() == 0) break;
		std::uniform_int_distribution<> distrib(0,list.size()-1);

		int p = distrib(gen);
		int st = i % 7; // Выбор из семи доступных декораций
		int px = list[p].x;
		int py = list[p].y;
		decors.push_back({ { (float)BLOCKW * px + BLOCKW/2, (float)BLOCKH * py + BLOCKH / 2}, "subground_" + std::to_string(st), 1.0f, true });
		// Убираем клетки рядом и по совпадению x y
		std::erase_if(list, [px, py](const sf::Vector2i& cell) { return (abs(cell.x - px) <= 2) && (abs(cell.y - py) <= 2); });
		std::erase_if(list, [px, py](const sf::Vector2i& cell) { return (cell.x == px) || (cell.y == py) ; });
	}

	return true;
}

bool Game::loadTexts(const std::string& filename)
{
	texts.loadFromFile(filename);
	return true;
}

bool Game::isUnitExist(int uid) const
{
	for (int i = 0; i < units.size(); i++)
		if (units[i].getUID() == uid) return true;
	return false;
}

int Game::getWidth() const {
	return width;
}

int Game::getHeight() const {
	return height;
}

Terrain Game::getMap(int i, int j) const {
	return map.getValue(i, j);
}

void Game::addUnit(const GameUnit & unit) {
	units.push_back(unit);
}

void Game::deleteUnitLater(int uid)
{
	for (int i = 0; i < units.size(); i++)
		if (units[i].getUID() == uid) {
			units[i].setRemoved();
			break;
		}
}

bool Game::isHard1() const
{
	return (difficulty == Difficulty::Norm) || (difficulty == Difficulty::Hard);
}

bool Game::isHard2() const
{
	return (difficulty == Difficulty::Hard);
}

std::optional<int> Game::findUnitAt(float viewx, float viewy) const
{
	// Примитивная реализация
	for (int i = 0; i < units.size(); i++)
		if (units[i].isXYInUnit(viewx, viewy))
			return units[i].getUID();
	return std::nullopt;
}

std::vector<int> Game::findVisibleUnitsInRect(float viewx1, float viewy1, float viewx2, float viewy2) const {
	std::vector<int> uids;
	for (int i = 0; i < units.size(); i++)
		if (units[i].isUnitInRect(viewx1, viewy1, viewx2, viewy2))
			if (!isFog(units[i].getXY().x, units[i].getXY().y))
				uids.push_back(units[i].getUID());
	return uids;
}

int Game::getUnitCount() const {
	return units.size();
}

const GameUnit& Game::getUnit(int i) const
{
	return units[i];
}

int Game::getDecorCount() const
{
	return decors.size();
}

const Decor& Game::getDecor(int i) const
{
	return decors[i];
}

const GameUnit& Game::getUnitByUID(int uid) const
{
	for (int i = 0; i < units.size(); i++)
		if (units[i].getUID() == uid)
			return units[i];
	return staticemptyunit;
}

void Game::setTargetToUnit(int uid, int targetx, int targety)
{
	for (int i = 0; i < units.size(); i++)
		if (units[i].getUID() == uid) {
			units[i].setTarget(targetx, targety);
			return;
		}
}

void Game::setSecondaryTargetToUnit(int uid, int targetx, int targety)
{
	for (int i = 0; i < units.size(); i++)
		if (units[i].getUID() == uid) {
			units[i].setSecondaryTarget(targetx, targety);
			return;
		}
}

void Game::clearFogAt(int x, int y, int dist)
{
	clearFogAt({ x,y }, dist);
}

void Game::setSeed(int seed)
{
	this->seed = seed;
}

bool Game::sendUnitAction(int uid, const UnitAction & action)
{
	for (int i = 0; i < units.size(); i++)
		if (units[i].getUID() == uid) return units[i].sendAction(action);
	return false;
}

bool Game::cancelUnitWorkingAction(int uid)
{
	for (int i = 0; i < units.size(); i++)
		if (units[i].getUID() == uid) return units[i].cancelWorkingAction();
	return false;
}

std::optional<sf::Vector2i> Game::getFirstFreePosNear(const GameUnit & unit) const
{
	std::vector<sf::Vector2i> nears;
	for (int i = -1; i < unit.getSize().x + 1; i++)
		nears.push_back({ i, -1 });

	for (int i = 0; i < unit.getSize().y + 1; i++)
		nears.push_back({ unit.getSize().x, i });

	for (int i = unit.getSize().x - 1; i >= -1; i--)
		nears.push_back({ i, unit.getSize().y });

	for (int i = unit.getSize().y - 1; i >= 0; i--)
		nears.push_back({ -1, i });

	Vector2D<bool> busymap(width, height,false);
	busymap.setOutboundValue(false) ;

	// Нужно вынести в отдельный блок построения полной карты занятости
	for (int x = 0; x < width; x++)
		for (int y = 0; y < height; y++)
			if (!canWalkOnTerrain(getMap(x, y))) busymap.setValue(x, y, true);
	for (int j = 0; j < units.size(); j++)
		units[j].updateBusyMap(busymap);

	for (auto i = 0; i < nears.size(); i++)
		if (!busymap.getValue(unit.getXY().x + nears[i].x, unit.getXY().y + nears[i].y))
			return sf::Vector2i({unit.getXY().x + nears[i].x, unit.getXY().y + nears[i].y });

	return std::nullopt;
}

// Много дублирования с аналогичными процедурами
// Не учитывает случаи, когда уже нет свободных клетов рядом и надо искать дальше
std::optional<sf::Vector2i> Game::getFirstFreePosNearPoint(int px, int py) const
{
	// Повтор универсального набора смежных точек
	std::array<sf::Vector2i,8> nears;
	nears[0].x = -1; nears[0].y = -1;
	nears[1].x = 0; nears[1].y = -1;
	nears[2].x = 1; nears[2].y = -1;
	nears[3].x = 1; nears[3].y = 0;
	nears[4].x = 1; nears[4].y = 1;
	nears[5].x = 0; nears[5].y = 1;
	nears[6].x = -1; nears[6].y = 1;
	nears[7].x = -1; nears[7].y = 0;

	Vector2D<bool> busymap(width, height, false);
	busymap.setOutboundValue(true); // Обязательно true, чтобы не ставило за границу экрана

	// Нужно вынести в отдельный блок построения полной карты занятости
	for (int x = 0; x < width; x++)
		for (int y = 0; y < height; y++)
			if (!canWalkOnTerrain(getMap(x, y))) busymap.setValue(x, y, true);
	for (int j = 0; j < units.size(); j++)
		units[j].updateBusyMap(busymap);

	for (auto i = 0; i < nears.size(); i++)
		if (!busymap.getValue(px + nears[i].x, py + nears[i].y))
			return sf::Vector2i({ px + nears[i].x, py + nears[i].y });

	return std::nullopt;
}

// Грубая и неточная реализация
std::optional<sf::Vector2i> Game::getFirstFreePosFor2x2Building(const GameUnit& unit) const
{
	std::vector<sf::Vector2i> nears;
	for (int i = -5; i < unit.getSize().x + 5; i++) {
		nears.push_back({ i, -5 });
		nears.push_back({ i, +5 });
	}

	for (int i = -5; i < unit.getSize().x + 5; i++) {
		nears.push_back({ -5, i });
		nears.push_back({ +5, i });
	}

	Vector2D<bool> busymap(width, height, false);
	busymap.setOutboundValue(true); // Здесь используется true, чтобы здания не спавнились за краем карты

	// Нужно вынести в отдельный блок построения полной карты занятости
	for (int x = 0; x < width; x++)
		for (int y = 0; y < height; y++)
			if (!canWalkOnTerrain(getMap(x, y))) busymap.setValue(x, y, true);
	for (int j = 0; j < units.size(); j++)
		units[j].updateBusyMap(busymap);

	while (nears.size() > 0) {
		int idx = rand() % nears.size();
		auto p = nears[idx] + unit.getXY();
		if	((!busymap.getValue(p.x, p.y)) &&
			(!busymap.getValue(p.x + 1, p.y)) &&
			(!busymap.getValue(p.x, p.y + 1)) &&
			(!busymap.getValue(p.x + 1, p.y + 1)))
			return sf::Vector2i({ p.x, p.y });
		nears.erase(nears.begin() + idx);
	}

	return std::nullopt;
}

int Game::getEnergy() const
{
	return (int)energy;
}

int Game::getMaxEnergy() const
{
	int max = 0;
	for (int i = 0; i < units.size(); i++)
		if (units[i].isComponent<ComponentStore>()) max += units[i].getComponent<ComponentStore>()->getCapacity();
	return max;
}

bool Game::decEnergy(int value)
{
	if (getEnergy() < value) return false;
	energy -= value;
	return true;
}

bool Game::incEnergy(int value)
{
	energy += value;
	return true;
}

int Game::getMaxUnicornCount() const
{
	int max = 0;
	for (int i = 0; i < units.size(); i++)
		if (units[i].isComponent<ComponentHouse>()) max += units[i].getComponent<ComponentHouse>()->getUnitSupport();
	return max;
}

std::string Game::getUnicornCountInfo() const
{
	return std::format("{}/{}", getUnicornCount(), getMaxUnicornCount());
}

std::string Game::getEnergyInfo() const
{
	return std::format("{}/{}", getEnergy(), getMaxEnergy());
}

int Game::getUnicornCount() const
{
	return std::count_if(units.begin(), units.end(), [](auto& unit) {return unit.template isComponent<ComponentUnicorn>(); });
}

int Game::getCountByComponent(const std::string& compname) const
{
	return std::count_if(units.begin(), units.end(), [compname](auto& unit) {return unit.hasComponentByName("Component" + compname); });
}

const std::vector<GameTask>& Game::getTasks() const
{
	return tasks;
}

void Game::addNewTask(const std::string & code, const std::string& text)
{
	tasks.push_back({ GameTaskStatus::Active, code, trText(text) });
}

void Game::setTaskCompleted(const std::string& code)
{
	for (int i = 0; i < tasks.size(); i++)
		if (tasks[i].code == code) tasks[i].status = GameTaskStatus::Completed;
}

void Game::setTaskCancelled(const std::string& code)
{
	for (int i = 0; i < tasks.size(); i++)
		if (tasks[i].code == code) tasks[i].status = GameTaskStatus::Cancelled;
}

bool Game::isTaskCompleted(const std::string& code) const
{
	for (int i = 0; i < tasks.size(); i++)
		if (tasks[i].code == code) return tasks[i].status == GameTaskStatus::Completed;
	return false;
}

void Game::addTeleportationEffect(float x, float y)
{
	teleportation_effect = { x,y };
}

void Game::addGameEvent(AudioEffect effect, sf::Vector2f pos)
{
	audioeffects.push_back({ effect,pos });
	lasteventpos = pos;
}

std::optional<sf::Vector2f> Game::getOnceTeleportationEffect()
{
	if (teleportation_effect) {
		auto buf = teleportation_effect;
		teleportation_effect = std::nullopt;
		return buf;
	}
	return std::nullopt;
}

std::vector<AudioEffectPosed> Game::getOnceAudioEffects()
{
	auto buf = audioeffects;
	audioeffects.clear();
	return buf;
}

const std::vector<Mushroom>& Game::getMushrooms(int x, int y) const
{
	return mushrooms.getMushrooms(x, y);
}

bool Game::isMushroomsAt(int x, int y) const
{
	return mushrooms.getMushroomStage(x, y) > 0;
}

bool Game::isMushroomsExist() const
{
	return mushrooms.isMushroomsExist();
}

void Game::setMushroomsPeriodGrown(int value)
{
	mushrooms.setPeriodGrown(value);
}

void Game::setMushrooms(int x, int y, int cnt)
{
	mushrooms.setMushrooms(x, y, cnt);
}

std::optional<sf::Vector2f> Game::getLastEventPos() const
{
	return lasteventpos;
}

void Game::addComponentToUnitByUID(int uid, UnitComponent* component)
{
	for (int i = 0; i < units.size(); i++)
		if (units[i].getUID() == uid) units[i].addComponent(component);
}

void Game::setShieldToUnit(int uid, int value) {
	for (int i = 0; i < units.size(); i++)
		if (units[i].getUID() == uid) units[i].setShield(value);
}

int Game::getLaserCount() const {
	return lasers.size();
}

int Game::getLaserCount(LaserType lt) const
{
	return std::count_if(lasers.begin(), lasers.end(), [lt](auto& laser) {return laser.type == lt; });
}

Laser Game::getLaser(int i) const
{
	return lasers[i];
}

Json::Value Game::getConfigEnemy() const {
	return jsonEnemys;
}

Json::Value Game::getConfigUnit() const {
	return jsonUnits;
}

Json::Value Game::getConfigAction() const {
	return jsonActions;
}

Json::Value Game::getConfigComponent() const {
	return jsonComponents;
}

void Game::update(float dt)
{
	// Сначала обновляем карту занятости ячеек
	Vector2D<bool> busymap(width, height,false);
		
	if (timerleft > 0.0f) timerleft -= dt;

	for (int x = 0; x < width; x++)
		for (int y = 0; y < height; y++)
			if (!canWalkOnTerrain(getMap(x, y))) busymap.setValue(x, y, true);

	// Потом для каждого юнита обновляем всю карту занятости по новой, и двигаем его. 
	// Иначе два юнита могут войти в одну свободную ячейку
	for (int i = 0; i < units.size(); i++) {
		auto localbusymap = busymap;
		UnitMover mover(&localbusymap);
		for (int j = 0; j < units.size(); j++)
			units[j].updateBusyMap(localbusymap);

		mover.updateUnit(units[i]);
	}

	// И потом уже работаем с обновлением юнитов
	for (int i = 0; i < units.size(); i++) {
		units[i].update(dt);
		// Разгон тумана войны для юнитов с этим компонентом
		if (units[i].isComponent<ComponentClearFog>()) clearFogAt(units[i].getXY(), 6);
	}
	
	// Обновление урона от грибов для всех, кто получает урон от врагов
	// Это не очень правильное решение, нужно сделать отдельный грибной компонент урона
	for (int i = 0; i < units.size(); i++)
		if (units[i].isComponent<ComponentEnemyTarget>())
			if (int stage = mushrooms.getMushroomStage(units[i].getXY().x, units[i].getXY().y); stage > 0) {
				units[i].decHealth(stage * dt);
				trySetUnderAttackEffect(units[i]);
			}

	mushrooms.update(dt);
	counter_under_attack.update(dt);
	counter_magic_overfill.update(dt);
	
	for (int i = 0; i < history.size(); i++)
		if (history[i].duration > 0) history[i].duration -= dt;

	// Поиск академии
	bool allowworkinaction = false;
	bool allowworkinmoving = false;
	magiceconomy = false;
	float distk = 1.0f;
	for (int i = 0; i < units.size(); i++)
		if (const auto* academy = units[i].getComponent<ComponentAcademy>()) {
			if (academy->allowWorkWhileAction()) allowworkinaction = true;
			if (academy->allowWorkWhileMoving()) allowworkinmoving = true;
			if (academy->isMagicEconomy()) magiceconomy = true;
			if (academy->isLongDist()) distk = 1.5f;
		}

	// Временная поправка для позиции лазера
	sf::Vector2f laserfix;

	// Построение лазеров для рендера и действия с ними
	lasers.clear();
	int cached_maxenergy = getMaxEnergy(); // Временный механизм кэширования
	for (int i = 0; i < units.size(); i++) {
		if (units[i].isComponent<ComponentUnicorn>())
			switch (units[i].getLastMoving()) {
				case Moving::Left: laserfix = { -23, -25 }; break;
				case Moving::Right: laserfix = { 23, -25 }; break;
				case Moving::Up: laserfix = { 0, -30 }; break;
				case Moving::Down: laserfix = { 0, -20 }; break;
				case Moving::LeftUp: laserfix = { -17, -26 }; break;
				case Moving::RightUp: laserfix = { 17, -26 }; break;
				case Moving::LeftDown: laserfix = { -16, -8 }; break;
				case Moving::RightDown: laserfix = { 17, -8 }; break;
			}
		else
		if (units[i].isComponent<ComponentPortal>())
			laserfix = { 0, -63 };
		else
			laserfix = { -10, -30 };
		if (const auto* harvester = units[i].getComponent<ComponentHarvester>()) {
			if (units[i].isCanActed(allowworkinaction,allowworkinmoving)) {
				if (energy < cached_maxenergy) {
					FinderByBestDistance finder(harvester->getHarvestDistance() * distk, units[i].getView());
					for (int j = 0; j < units.size(); j++)
						if (units[j].isComponent<ComponentResource>())
							finder.addPos(units[j].getView(), j);
					if (auto res_idx = finder.getBestIndex()) {
						energy += harvester->getHarvestRate() * units[*res_idx].getComponent<ComponentResource>()->getResourceEfficient() * dt;
						units[*res_idx].decHealth(harvester->getHarvestRate() * dt);
						lasers.push_back({ units[i].getView() + laserfix,
							units[*res_idx].getView(), LaserType::Harvest, SeedStore::getSeedByUIDAndLaserType(units[i].getUID(),LaserType::Harvest) });
					}
				}
			}
		}
		if (auto* healer = units[i].getComponent<ComponentHealer>()) {
			if (units[i].isCanActed(allowworkinaction, allowworkinmoving)) {
				FinderByBestDistance finder(healer->getHealerDistance() * distk, units[i].getView());
				for (int j = 0; j < units.size(); j++)
					if (units[j].isComponent<ComponentUnicorn>())
						if (units[j].getHealthPerMax()<1.0) // Если юнит поврежден
							if (units[j].getUID() != units[i].getUID()) // Себя лечить нельзя
								finder.addPos(units[j].getView(), j);
				if (auto res_idx = finder.getBestIndex()) {
					if (energy >= healer->getHealerEnergyCost() * dt) {
						if (!healer->isLocked()) {
							energy -= healer->getHealerEnergyCost() * dt;
							healer->setActive(true);
							units[*res_idx].incHealth(healer->getHealerRate() * dt);
							lasers.push_back({ units[i].getView() + laserfix,
								units[*res_idx].getView(), LaserType::Heal, SeedStore::getSeedByUIDAndLaserType(units[i].getUID(),LaserType::Heal) });
						}
					}
					else {
						if (healer->isActive()) healer->LockTemporary();
					}
				}
			}
		}
		if (const auto* attacker = units[i].getComponent<ComponentAttacker>()) {
			if (units[i].isCanActed(allowworkinaction, allowworkinmoving)) {
				FinderByBestDistance finder(attacker->getAttackDistance() * distk, units[i].getView());
				// Сначала ищем врагов, которые могут атаковать танк в ответ
				for (int j = 0; j < units.size(); j++)
					if (units[j].isComponent<ComponentMeleeEnemy>())
						finder.addPos(units[j].getView(), j);
				auto res_idx = finder.getBestIndex();
				// И если не нашли, тогда ищем вообще всех врагов
				if (!res_idx) {
					finder.reset();
					for (int j = 0; j < units.size(); j++)
						if (units[j].isComponent<ComponentEnemy>())
							finder.addPos(units[j].getView(), j);
				}
				// После этого, уже пытаемся атаковать
				if (auto res_idx = finder.getBestIndex()) {
					units[*res_idx].decHealth(attacker->getAttackValue() * dt);
					lasers.push_back({ units[i].getView() + laserfix,
						units[*res_idx].getView(), LaserType::Attack, SeedStore::getSeedByUIDAndLaserType(units[i].getUID(),LaserType::Attack) });
					if (auto* meleeenemy = units[*res_idx].getComponent<ComponentMeleeEnemy>())
						meleeenemy->setTargetToUnit(units[i].getUID());
				}
			}
		}
		if (const auto* detoxer = units[i].getComponent<ComponentDetoxer>()) {
			if (units[i].isCanActed(allowworkinaction, allowworkinmoving)) {
				FinderByBestDistance finder(detoxer->getDetoxDistance() * distk, units[i].getView());
				// Ищем грибные зоны
				for (int x = 0; x < width; x++)
					for (int y = 0; y < height; y++)
						for (auto m : mushrooms.getMushrooms(x, y))
							finder.addPos(sf::Vector2f(BLOCKW * x + m.x, BLOCKH * y + m.y), m.index);
				if (auto res_idx = finder.getBestIndex()) {
					mushrooms.attackMushrooms(*res_idx, detoxer->getDetoxValue()* dt);
					lasers.push_back({ units[i].getView() + laserfix,
						*finder.getBestPos(), LaserType::Detox, SeedStore::getSeedByUIDAndLaserType(units[i].getUID(),LaserType::Detox) });
				}
			}
		}
		if (auto* enemy = units[i].getComponent<ComponentMeleeEnemy>()) {
			// Блок отвечает за атаку на танк в зоне атаки - ближнее соприкосновение с учетом размеров объектов
			std::vector<int> targets;
			for (int j = 0; j < units.size(); j++)
				if (units[j].isComponent<ComponentEnemyTarget>() && units[i].isUnitNearUnit(units[j]))
					targets.push_back(j);

			if ((targets.size() > 0) && (enemy->isAttackReady())) {
				std::optional<int> idx_attack = std::nullopt;
				// Сначала пробуем атаковать именно те юниты, которые  могут атаковать в ответ
				for (int j : targets)
					if (units[j].isComponent<ComponentAttacker>()) idx_attack = j;
				// И если танки не нашли, то все остальные цели, любая
				if (!idx_attack) idx_attack = targets[0];

				units[*idx_attack].decHealth(enemy->getAttackValue());
				enemy->resetAttackCounter();
				addGameEvent(AudioEffect::Hit, units[*idx_attack].getView());
				// Экспресс-заплатка, чтобы не было сигнала об атаке по кристаллам в миссии с драконом
				if (!units[*idx_attack].isComponent<ComponentResource>())
					trySetUnderAttackEffect(units[*idx_attack]);
			}

			// Блок отвечает за преследование танка, вошедшего в зону зрения
			FinderByBestDistance finder_view(enemy->getViewDistance(), units[i].getView());
			// Аналогично, сначала ищем вражеские юниты, способные атаковать
			for (int j = 0; j < units.size(); j++)
				if (units[j].isComponent<ComponentEnemyTarget>() && units[j].isComponent<ComponentAttacker>())
					finder_view.addPos(units[j].getView(), j);
			auto res_idx = finder_view.getBestIndex();
			if (!res_idx) {
				// Если не нашли, тогда все остальные юниты, которые можно атаковать
				finder_view.reset();
				for (int j = 0; j < units.size(); j++)
					if (units[j].isComponent<ComponentEnemyTarget>())
						finder_view.addPos(units[j].getView(), j);
			}
			if (auto res_idx = finder_view.getBestIndex())
				enemy->setTargetToUnit(units[*res_idx].getUID());
		}
		if (auto* acid = units[i].getComponent<ComponentAcidEnemy>()) {
			// Блок отвечает за отравление объектов
			std::vector<int> targets;
			for (int j = 0; j < units.size(); j++)
				if (units[j].isComponent<ComponentEnemyTarget>())
					if ((units[j].getView() - units[i].getView()).length() <= acid->getAttackDistance()) {
						units[j].decHealth(acid->getAttackValue() * dt);
						trySetUnderAttackEffect(units[j]);
					}
		}
	}

	// При удалении единорога дать эффект вспышки (обработка перед самым удалением)
	// Для прочих юнитов добавить останки на 30 секунд
	for (auto & unit: units)
		if (unit.isKilled()) {
			if (unit.isComponent<ComponentUnicorn>()) {
				addTeleportationEffect(unit.getView().x, unit.getView().y);
				addGameEvent(AudioEffect::Teleport, unit.getView());
			}
			else {
				decors.push_back({{ unit.getView().x, unit.getView().y}, unit.getCode()+"_corp", 30.0f, false});
				if (unit.isComponent<ComponentEnemy>()) {
					if (unit.isComponent<ComponentEnemyLair>())
						addGameEvent(AudioEffect::LairKilled, unit.getView());
					else
					if (unit.isComponent<ComponentAcidEnemy>()) // Заплатка для отравляющих грибных кристаллов
						addGameEvent(AudioEffect::TowerKilled, unit.getView());
					else
						addGameEvent(AudioEffect::MonsterKilled, unit.getView());
				}
				if (unit.isComponent<ComponentHarvesterTower>()) addGameEvent(AudioEffect::TowerKilled, unit.getView());
				if (unit.isComponent<ComponentAttackerTower>()) addGameEvent(AudioEffect::TowerKilled, unit.getView());
				if (unit.isComponent<ComponentHealerTower>()) addGameEvent(AudioEffect::TowerKilled, unit.getView());
				if (unit.isComponent<ComponentResource>()) addGameEvent(AudioEffect::CrystallKilled, unit.getView());
			}
		}

	// Удаление уничтоженных или удаленных вручную юнитов
	std::erase_if(units, [](const GameUnit& unit){ return unit.isKilled() || unit.isRemoved(); });

	// Обновление декораций
	for (int i = 0; i < decors.size(); i++)
		if (!decors[i].timeless) decors[i].left -= dt;

	// Удаление просроченных декораций
	std::erase_if(decors, [](const Decor& decor) { return decor.left<=0.0f; });

	// Ограничение магии
	if (energy > getMaxEnergy()) {
		energy = getMaxEnergy();
		if ((!counter_magic_overfill.isActive()) && (getMaxEnergy() > 0)) {
			addGameEvent(AudioEffect::MagicOverfill, sf::Vector2f{ 0,0 });
			counter_magic_overfill.upset(10.0f);
		}
	}

	try {
		if (!isGameOver()) {
			funcupdate();
			iswin = funcvictory();
			// Обязательно в независимом блоке, чтобы сначала проверяли победу, и если не найдено, то  потом поражение
			if (!isGameOver()) isfail = funcdefeat();
		}
	}
	catch (std::exception& e) {
		errmsg = std::string("Error script update\n")+e.what();
	}
}

bool Game::isFog(int i, int j) const
{
	return fog.getValue(i, j);
}

void Game::clearFogAt(const sf::Vector2i& pos, int dist)
{
	for (int dx = -dist; dx <= dist; dx++)
		for (int dy = -dist; dy <= dist; dy++)
			if (dx * dx + dy * dy < dist * dist) fog.setValue(pos.x + dx, pos.y + dy, false);
}

bool Game::isGameOver() const
{
	return isfail || iswin;
}

std::optional<std::string> Game::getTimerStr() const
{
	if (!istimervisible) return std::nullopt;
	if (timerleft <= 0) return std::nullopt;
	return std::format("{:02}:{:02}", (int)(timerleft / 60), (int)(timerleft) % 60);
}

int Game::getTimer() const
{
	return (int)(timerleft);
}

void Game::startTimer(int value)
{
	timerleft = value;
	istimervisible = true;
}

void Game::startHiddenTimer(int value)
{
	timerleft = value;
	istimervisible = false;
}

bool Game::isWin() const
{
	return iswin;
}

bool Game::isFail() const
{
	return isfail;
}

std::optional<sf::Vector2i> Game::getOnceNewViewPoint() {
	if (new_viewpoint) {
		sf::Vector2i buf = *new_viewpoint;
		new_viewpoint = std::nullopt;
		return buf;
	}
	return std::nullopt;
}

void Game::setNewViewPoint(int x, int y) {
	new_viewpoint = { x, y };
}

std::string Game::trText(const std::string& text) const {
	return (text.at(0) == '$') ? getText(text.substr(1)) : text;
}

void Game::addMessage(const std::string& icon, int duration, const std::string& text) {
	addMessageLater(icon, duration, 0, text);
}

void Game::addMessageLater(const std::string& icon, int duration, int delay, const std::string& text) {
	// Полезная функция, позволяет автоматически получать строки из внешнего файла, записывая их как $key, без использования game.getText
	history.push_back({ icon, (float)(duration+delay), (float)duration, trText(text) });
}

void Game::skipTekMessage() {
	bool skipok = false;
	for (int i = 0; i < history.size(); i++)
		if (history[i].duration > 0.0f) {
			if (!skipok) {
				history[i].duration = 0.0f;
				skipok = true;
			}
			else {
				if (history[i].duration > history[i].showafter) history[i].duration = history[i].showafter;
				break;
			}
		}
}

void Game::skipAllMessages() {
	for (int i = 0; i < history.size(); i++)
		if (history[i].duration > 0.0f)	history[i].duration = 0.0f;
}

std::vector<Message> Game::getTekMessages() const {
	std::vector<Message> res;
	for (int i = 0; i < history.size(); i++)
		if ((history[i].duration > 0.0f)&&(history[i].duration<history[i].showafter))
			res.push_back(history[i]);
	return res;
}

const std::vector<Message>& Game::getHistory() const
{
	return history;
}

bool Game::isActionAllowed(const std::string name) const
{
	return allowedactions.contains(name);
}

bool Game::isMagicEconomy() const
{
	return magiceconomy;
}

std::optional<std::string> Game::getErrMsg() const
{
	return errmsg;
}

std::string Game::getText(const std::string& name) const
{
	return texts.getStr(name);
}

void Game::allowAction(const std::string& name)
{
	if (!allowedactions.contains(name)) allowedactions.insert(name);
}

void Game::denyAction(const std::string& name)
{
	if (allowedactions.contains(name)) allowedactions.erase(name);
}

void Game::setFlag(const std::string& name)
{
	if (!flags.contains(name)) flags.insert(name);
}

void Game::clearFlag(const std::string& name)
{
	if (flags.contains(name)) flags.erase(name);
}

bool Game::isFlag(const std::string& name) const
{
	return flags.contains(name);
}

bool Game::isUnitNearXY(int uid, int x, int y) const
{
	auto xy = getUnitByUID(uid).getXY();
	if (xy.x == x) return abs(xy.y - y) <= 1;
	if (xy.y == y) return abs(xy.x - x) <= 1;
	return abs(xy.x - x) + abs(xy.y - y) == 2;
}

bool Game::isUnitNearXYDist(int uid, int x, int y, int dist) const
{
	auto xy = getUnitByUID(uid).getXY();
	return (xy.x - x) * (xy.x - x) + (xy.y - y) * (xy.y - y) <= dist * dist;
}

int Game::getUnitHealth(int uid) const
{
	return getUnitByUID(uid).get1Health();
}

void Game::incUnitMaxHealth(int uid, int value)
{
	for (int i = 0; i < units.size(); i++)
		if (units[i].getUID() == uid) {
			units[i].incMaxHealth(value);
			return;
		}
}
